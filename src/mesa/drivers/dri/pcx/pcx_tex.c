/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file pcx_tex.c
 * Textures: GL images kept as RGBA8 in system memory, placed per use
 * (format, blend approximation, wrap modes) as twiddled maps in local
 * memory bos, the variants of an image evicted least recently used.
 */

#include <stdlib.h>
#include <string.h>

#include "main/mtypes.h"
#include "main/samplerobj.h"
#include "main/teximage.h"
#include "main/texobj.h"
#include "main/texstore.h"
#include "main/mipmap.h"
#include "main/formats.h"
#include "main/glformats.h"
#include "swrast/swrast.h"
#include "util/u_math.h"
#include "util/u_memory.h"

#include "drm-uapi/pcx_drm.h"
#include "pcx_context.h"
#include "pcx_ioctl.h"
#include "pcx_tex.h"

/* variant key: format, modification, reference, placements, flip, log2 */
#define VKEY(fmt, mod, ref, ps, pt, flip, mip, l2) \
   ((uint32_t) (fmt) | ((uint32_t) (mod) << 3) | ((uint32_t) (ref) << 6) | \
    ((uint32_t) (ps) << 14) | ((uint32_t) (pt) << 17) | ((uint32_t) (flip) << 20) | \
    ((uint32_t) (mip) << 22) | ((uint32_t) (l2) << 23))

static mesa_format
pcxChooseTextureFormat(struct gl_context *ctx, GLenum target,
                       GLint internalFormat, GLenum format, GLenum type)
{
   return MESA_FORMAT_RGBA_UNORM8;
}

static struct gl_texture_object *
pcxNewTextureObject(struct gl_context *ctx, GLuint name, GLenum target)
{
   struct pcx_context *pmesa = PCX_CONTEXT(ctx);
   struct pcx_tex_obj *t = CALLOC_STRUCT(pcx_tex_obj);

   if (t == NULL)
      return NULL;
   _mesa_initialize_texture_object(ctx, &t->base, name, target);
   t->dirty = true;
   simple_mtx_lock(&pmesa->screen->tex_lock);
   list_addtail(&t->link, &pmesa->screen->textures);
   simple_mtx_unlock(&pmesa->screen->tex_lock);
   return &t->base;
}

static void
free_variants(struct pcx_tex_obj *t)
{
   unsigned i;

   for (i = 0; i < t->nvar; i++)
      pcx_bo_reference(&t->var[i].bo, NULL);
   t->nvar = 0;
}

static void
pcxDeleteTexture(struct gl_context *ctx, struct gl_texture_object *texObj)
{
   struct pcx_context *pmesa = PCX_CONTEXT(ctx);
   struct pcx_tex_obj *t = pcx_tex_obj(texObj);

   if (pmesa->tex == t) {
      pmesa->tex = NULL;
      pmesa->texvar = NULL;
   }
   /* the open scene holds its own references to the bos */
   free_variants(t);
   free(t->var);
   simple_mtx_lock(&pmesa->screen->tex_lock);
   list_del(&t->link);
   simple_mtx_unlock(&pmesa->screen->tex_lock);
   _mesa_delete_texture_object(ctx, texObj);
}

static void
pcxMapTextureImage(struct gl_context *ctx, struct gl_texture_image *texImage,
                   GLuint slice, GLuint x, GLuint y, GLuint w, GLuint h,
                   GLbitfield mode, GLubyte **map, GLint *stride)
{
   if (mode & GL_MAP_WRITE_BIT) {
      pcx_tex_obj(texImage->TexObject)->dirty = true;
      PCX_CONTEXT(ctx)->NewGLState |= _NEW_TEXTURE;
   }
   _swrast_map_teximage(ctx, texImage, slice, x, y, w, h, mode, map, stride);
}

static GLboolean
pcxAllocTextureImageBuffer(struct gl_context *ctx,
                           struct gl_texture_image *texImage)
{
   pcx_tex_obj(texImage->TexObject)->dirty = true;
   PCX_CONTEXT(ctx)->NewGLState |= _NEW_TEXTURE;
   return _swrast_alloc_texture_image_buffer(ctx, texImage);
}

bool
pcxEvictTextures(struct pcx_context *pmesa, uint64_t bytes)
{
   struct pcx_screen *screen = pmesa->screen;
   uint64_t freed = 0;

   simple_mtx_lock(&screen->tex_lock);
   list_for_each_entry(struct pcx_tex_obj, t, &screen->textures, link) {
      unsigned i, j = 0;

      for (i = 0; i < t->nvar; i++) {
         struct pcx_tex_variant *v = &t->var[i];

         if (v->scene_gen == pmesa->scene_gen && pmesa->scene_open) {
            t->var[j++] = *v;
            continue;
         }
         freed += v->bo ? v->bo->size : 0;
         pcx_bo_reference(&v->bo, NULL);
      }
      t->nvar = j;
      if (bytes && freed >= bytes)
         break;
   }
   simple_mtx_unlock(&screen->tex_lock);
   pmesa->texvar = NULL;
   pmesa->NewGLState |= _NEW_TEXTURE;
   return freed > 0;
}

void
pcxFreeTextures(struct pcx_context *pmesa)
{
   pcxEvictTextures(pmesa, 0);
}

/* Local memory for a variant: least recently used variants go first */
static struct pcx_bo *
alloc_local(struct pcx_context *pmesa, uint64_t size, uint32_t flags)
{
   struct pcx_screen *screen = pmesa->screen;
   struct pcx_bo *bo;

   for (;;) {
      bo = pcx_bo_create(&screen->bom, size, PCX_GEM_DOMAIN_LOCAL, flags, 0);
      if (bo || !pcxEvictTextures(pmesa, (flags & PCX_GEM_LOCAL_MIRROR) ? 2 * size : size))
         break;
   }
   if (!bo && pmesa->scene_open && !pcx_scene_empty(&pmesa->scene)) {
      /* the open scene's textures: render it, then they can go */
      pcxRenderScene(pmesa, true);
      pcxEvictTextures(pmesa, 0);
      bo = pcx_bo_create(&screen->bom, size, PCX_GEM_DOMAIN_LOCAL, flags, 0);
   }
   return bo;
}

/*
 * RGBA8 copy of GL level base + k (gw x gh) at the power of two size
 * tw x th (non power of two images rescaled), or the box filter of the
 * previous level where the GL chain ends
 */
static uint8_t *
level_copy(struct gl_context *ctx, struct gl_texture_object *tobj, unsigned k,
           unsigned gw, unsigned gh, unsigned tw, unsigned th,
           const uint8_t *prev, unsigned pw, unsigned ph)
{
   const int base = tobj->Attrib.BaseLevel;
   struct gl_texture_image *img = NULL;
   uint8_t *copy, *out;
   unsigned y;

   if (k == 0 || base + (int) k <= tobj->_MaxLevel)
      img = tobj->Image[0][base + k];
   out = malloc((size_t) tw * th * 4);
   if (!out)
      return NULL;
   if (img && img->Width == gw && (img->Height == gh || tobj->Target == GL_TEXTURE_1D)) {
      GLubyte *map;
      GLint stride;

      ctx->Driver.MapTextureImage(ctx, img, 0, 0, 0, gw, img->Height, GL_MAP_READ_BIT,
                                  &map, &stride);
      if (!map) {
         free(out);
         return NULL;
      }
      if (gw == tw && gh == th) {
         for (y = 0; y < th; y++)
            memcpy(out + (size_t) y * tw * 4, map + (ptrdiff_t) y * stride, tw * 4);
      } else {
         copy = malloc((size_t) gw * gh * 4);
         if (copy) {
            for (y = 0; y < gh; y++)
               memcpy(copy + (size_t) y * gw * 4, map + (ptrdiff_t) y * stride, gw * 4);
            pcx_tex_resample(copy, gw, gh, gw * 4, out, tw, th);
            free(copy);
         }
      }
      ctx->Driver.UnmapTextureImage(ctx, img, 0);
      return out;
   }
   if (k == 0 || !prev) {
      free(out);
      return NULL;
   }
   pcx_tex_box(prev, pw, ph, pw * 4, out);
   return out;
}

struct pcx_vparams {
   enum pcx_texfmt fmt;
   enum pcx_texmod mod;
   uint8_t ref;
   uint8_t place_s, place_t;
   unsigned log2;
   bool mipmap;
   bool alpha_only;
   uint32_t border;
   unsigned gw, gh;		/* GL base image */
   unsigned w2, h2;		/* its power of two size (rescaled) */
};

static bool
build_variant(struct pcx_context *pmesa, struct gl_texture_object *tobj,
              const struct pcx_vparams *p, struct pcx_tex_variant *v)
{
   struct gl_context *ctx = &pmesa->glCtx;
   const unsigned n = 1u << p->log2;
   struct pcx_texlayout l;
   uint8_t *prev = NULL;
   unsigned pw = 0, ph = 0;
   uint16_t *words;
   uint8_t *map;
   uint64_t bank;
   unsigned k, levels;
   bool ok = true;

   pcx_tex_layout(&l, p->log2, p->mipmap, p->fmt);
   bank = ALIGN((uint64_t) l.span * 2, 64);
   v->bo = alloc_local(pmesa, bank, l.mipmap ? PCX_GEM_LOCAL_MIRROR : 0);
   if (!v->bo)
      return false;
   map = pcx_bo_map(v->bo);
   words = malloc((size_t) n * n * sizeof(*words));
   if (!map || !words) {
      free(words);
      pcx_bo_reference(&v->bo, NULL);
      return false;
   }

   levels = l.mipmap ? p->log2 + 1 : 1;
   for (k = 0; k < levels && ok; k++) {
      const unsigned nk = n >> k, lk = p->log2 - k;
      struct pcx_texplace pl;
      unsigned count, cw, ch;
      uint64_t off;
      uint8_t *cur;

      cw = MAX2(p->w2 >> k, 1);
      ch = MAX2(p->h2 >> k, 1);
      cur = level_copy(ctx, tobj, k, MAX2(p->gw >> k, 1), MAX2(p->gh >> k, 1),
                       cw, ch, prev, pw, ph);
      if (!cur) {
         ok = false;
         break;
      }
      pl.w = MIN2(cw, nk);
      pl.h = MIN2(ch, nk);
      pl.n = nk;
      pl.place_s = p->place_s;
      pl.place_t = p->place_t;
      pl.border = p->border;
      if (p->alpha_only) {
         unsigned i;

         /* GL_ALPHA: the fragment's colour passes, texels are white */
         for (i = 0; i < cw * ch; i++)
            cur[4 * i] = cur[4 * i + 1] = cur[4 * i + 2] = 255;
      }
      pcx_tex_build_level(&pl, cur, cw * 4, p->fmt, p->mod, p->ref, words);
      count = p->fmt == PCX_TF_332 ? nk * nk / 2 : nk * nk;
      off = (l.level_bank[lk] ? bank : 0) + (uint64_t) l.level_off[lk] * 2;
      if (l.mipmap && (l.level_off[lk] & 1)) {
         /* the 1 x 1 level: low half word, the chain's word 0 unused */
         *(uint32_t *) (map + off - 2) = pcx_le32(words[0]);
      } else {
         pcx_tex_pack_dwords(words, count, (uint32_t *) (map + off));
      }
      free(prev);
      prev = cur;
      pw = cw;
      ph = ch;
   }
   free(prev);
   free(words);
   if (!ok) {
      pcx_bo_reference(&v->bo, NULL);
      return false;
   }
   v->texword = pcx_tex_control(&l, (uint32_t) (v->bo->offset >> 1));
   v->mipmap = l.mipmap;
   v->log2 = p->log2;
   return true;
}

static bool
is_mipmap_filter(GLenum f)
{
   return f != GL_NEAREST && f != GL_LINEAR;
}

/* One direction: clamp padding (2 x), replicated mirror or the hardware flip */
enum { DIR_REPEAT, DIR_MIRROR, DIR_CLAMP, DIR_BORDER, DIR_CLAMP_HALF };

/* GL_CLAMP with linear filters reaches the border colour half way */
static unsigned
wrap_class(GLenum w, bool linear)
{
   switch (w) {
   case GL_REPEAT:
      return DIR_REPEAT;
   case GL_MIRRORED_REPEAT:
      return DIR_MIRROR;
   case GL_CLAMP_TO_BORDER:
      return DIR_BORDER;
   case GL_CLAMP:
      return linear ? DIR_CLAMP_HALF : DIR_CLAMP;
   default:
      return DIR_CLAMP;
   }
}

static inline bool
is_clamp(unsigned d)
{
   return d == DIR_CLAMP || d == DIR_BORDER || d == DIR_CLAMP_HALF;
}

static inline uint8_t
pad_place(unsigned d)
{
   return d == DIR_BORDER ? PCX_PLACE_BORDER : d == DIR_CLAMP_HALF ? PCX_PLACE_EDGE_HALF :
          PCX_PLACE_EDGE;
}

static enum pcx_texfmt
choose_fmt(const struct pcx_context *pmesa, const struct gl_texture_image *img,
           bool opaque, bool mip, enum pcx_texmod mod)
{
   const bool alpha = mod == PCX_TEXMOD_ADD || mod == PCX_TEXMOD_ADD_ALPHA ||
                      mod == PCX_TEXMOD_MODULATE || mod == PCX_TEXMOD_MODULATE_INV ||
                      _mesa_base_format_has_channel(img->_BaseFormat,
                                                    GL_TEXTURE_ALPHA_TYPE);

   if (alpha && !opaque) {
      if (pmesa->screen->q.tex1555 && img->InternalFormat == GL_RGB5_A1)
         return PCX_TF_1555;
      return PCX_TF_4444;
   }
   if (img->InternalFormat == GL_R3_G3_B2 && !mip)
      return PCX_TF_332;
   if (pmesa->screen->q.tex1555 && img->InternalFormat == GL_RGB4)
      return PCX_TF_444;
   return PCX_TF_555;
}

bool
pcxUpdateTextureState(struct gl_context *ctx, enum pcx_texmod mod, uint8_t ref,
                      bool opaque)
{
   struct pcx_context *pmesa = PCX_CONTEXT(ctx);
   struct pcx_state *st = &pmesa->st;
   struct gl_texture_object *tobj = ctx->Texture.Unit[0]._Current;
   const struct gl_sampler_object *samp;
   struct gl_texture_image *img;
   struct pcx_tex_obj *t;
   struct pcx_tex_variant *v = NULL;
   struct pcx_vparams p;
   unsigned dir_s, dir_t, w, h, ns, nt, i;
   bool pad_s, pad_t, shrink_s = false, shrink_t = false, flip_s = false, flip_t = false;
   GLubyte bc[4];

   pmesa->tex = NULL;
   pmesa->texvar = NULL;
   if (!tobj || !(ctx->Texture._EnabledCoordUnits & 1) ||
       (tobj->Target != GL_TEXTURE_1D && tobj->Target != GL_TEXTURE_2D))
      return false;
   t = pcx_tex_obj(tobj);
   img = tobj->Image[0][tobj->Attrib.BaseLevel];
   if (!img || !img->Width)
      return false;
   samp = _mesa_get_samplerobj(ctx, 0);
   memset(&p, 0, sizeof(p));
   p.gw = img->Width;
   p.gh = tobj->Target == GL_TEXTURE_1D ? 1 : img->Height;
   /* non power of two images rescaled to the next power of two, 256 at most */
   w = MIN2(util_next_power_of_two(p.gw), PCX_MAX_TEXTURE_SIZE);
   h = MIN2(util_next_power_of_two(p.gh), PCX_MAX_TEXTURE_SIZE);
   p.w2 = w;
   p.h2 = h;

   p.mipmap = is_mipmap_filter(samp->Attrib.MinFilter) && tobj->_MaxLevel > tobj->Attrib.BaseLevel;
   p.mipmap |= is_mipmap_filter(samp->Attrib.MinFilter) && w == 1 && h == 1;
   p.fmt = choose_fmt(pmesa, img, opaque && mod != PCX_TEXMOD_ATEST_OPAQUE, p.mipmap, mod);
   if (p.fmt == PCX_TF_332)
      p.mipmap = false;
   p.mod = mod;
   p.alpha_only = img->_BaseFormat == GL_ALPHA;
   p.ref = (mod == PCX_TEXMOD_ATEST || mod == PCX_TEXMOD_ATEST_OPAQUE) ? ref : 0;

   {
      const bool linear = samp->Attrib.MagFilter == GL_LINEAR ||
                          samp->Attrib.MinFilter == GL_LINEAR ||
                          samp->Attrib.MinFilter == GL_LINEAR_MIPMAP_NEAREST ||
                          samp->Attrib.MinFilter == GL_LINEAR_MIPMAP_LINEAR;

      dir_s = wrap_class(samp->Attrib.WrapS, linear);
      dir_t = tobj->Target == GL_TEXTURE_1D ? DIR_REPEAT :
              wrap_class(samp->Attrib.WrapT, linear);
   }
   pad_s = is_clamp(dir_s) && !pmesa->screen->q.clamp_shrink;
   pad_t = is_clamp(dir_t) && !pmesa->screen->q.clamp_shrink;
   if (pad_s && 2 * w > PCX_MAX_TEXTURE_SIZE)
      pad_s = false;
   if (pad_t && 2 * h > PCX_MAX_TEXTURE_SIZE)
      pad_t = false;
   shrink_s = is_clamp(dir_s) && !pad_s;
   shrink_t = is_clamp(dir_t) && !pad_t;
   ns = pad_s ? 2 * w : w;
   nt = pad_t ? 2 * h : h;
   p.log2 = util_logbase2(MAX3(ns, nt, 1u << PCX_MIN_TEX_LOG2));
   if (p.log2 > PCX_MAX_TEX_LOG2)
      p.log2 = PCX_MAX_TEX_LOG2;

   /* mirrored repeat: replicated mirror where it fits, else the hardware flip */
   p.place_s = pad_s ? pad_place(dir_s) : PCX_PLACE_REPEAT;
   p.place_t = pad_t ? pad_place(dir_t) : PCX_PLACE_REPEAT;
   if (dir_s == DIR_MIRROR) {
      if (2 * w <= (1u << p.log2))
         p.place_s = PCX_PLACE_MIRROR;
      else
         flip_s = p.log2 < PCX_MAX_TEX_LOG2;
   }
   if (dir_t == DIR_MIRROR) {
      if (2 * h <= (1u << p.log2))
         p.place_t = PCX_PLACE_MIRROR;
      else
         flip_t = p.log2 < PCX_MAX_TEX_LOG2;
   }
   for (i = 0; i < 4; i++)
      UNCLAMPED_FLOAT_TO_UBYTE(bc[i], samp->Attrib.state.border_color.f[i]);
   memcpy(&p.border, bc, 4);

   if (t->dirty) {
      free_variants(t);
      t->dirty = false;
   }
   const uint32_t key = VKEY(p.fmt, p.mod, p.ref, p.place_s, p.place_t,
                             flip_s | flip_t << 1, p.mipmap, p.log2);
   for (i = 0; i < t->nvar; i++)
      if (t->var[i].key == key && t->var[i].border == p.border) {
         v = &t->var[i];
         break;
      }
   if (!v) {
      struct pcx_tex_variant nv;

      memset(&nv, 0, sizeof(nv));
      if (!build_variant(pmesa, tobj, &p, &nv))
         return false;
      nv.key = key;
      nv.border = p.border;
      if (t->nvar == t->var_cap) {
         const unsigned cap = t->var_cap ? 2 * t->var_cap : 2;
         struct pcx_tex_variant *nvv = realloc(t->var, cap * sizeof(*nvv));

         if (!nvv) {
            pcx_bo_reference(&nv.bo, NULL);
            return false;
         }
         t->var = nvv;
         t->var_cap = cap;
      }
      t->var[t->nvar] = nv;
      v = &t->var[t->nvar++];
   }

   {
      const float n = (float) (1u << p.log2);

      v->us = shrink_s ? (w - 1.0f) / n : w / n;
      v->uo = shrink_s ? 0.5f / n : 0.0f;
      v->vs = shrink_t ? (h - 1.0f) / n : h / n;
      v->vo = shrink_t ? 0.5f / n : 0.0f;
      v->rebase_s = (dir_s == DIR_REPEAT || p.place_s == PCX_PLACE_MIRROR) ? 1 : flip_s ? 2 : 0;
      v->rebase_t = (dir_t == DIR_REPEAT || p.place_t == PCX_PLACE_MIRROR) ? 1 : flip_t ? 2 : 0;
      v->flip = (flip_s ? PCX_TSP_FLIP_U : 0) | (flip_t ? PCX_TSP_FLIP_V : 0);
      st->tex_size = n;
   }

   simple_mtx_lock(&pmesa->screen->tex_lock);
   t->stamp = ++pmesa->screen->tex_stamp;
   list_del(&t->link);
   list_addtail(&t->link, &pmesa->screen->textures);
   simple_mtx_unlock(&pmesa->screen->tex_lock);

   pmesa->tex = t;
   pmesa->texvar = v;
   pmesa->tex_filter = (samp->Attrib.MagFilter == GL_LINEAR ||
                        samp->Attrib.MinFilter == GL_LINEAR ||
                        samp->Attrib.MinFilter == GL_LINEAR_MIPMAP_NEAREST ||
                        samp->Attrib.MinFilter == GL_LINEAR_MIPMAP_LINEAR) ?
                       PCX_FILTER_BILINEAR : PCX_FILTER_POINT;
   st->texword = v->texword;
   st->us = v->us;
   st->vs = v->vs;
   st->uo = v->uo;
   st->vo = v->vo;
   st->rebase_s = v->rebase_s;
   st->rebase_t = v->rebase_t;
   st->mipmap = v->mipmap;
   st->mip_bias = (int) lrintf(ctx->Texture.Unit[0].LodBias + samp->Attrib.LodBias);
   st->ctrl |= v->flip;
   return true;
}

void
pcxInitTextureFuncs(struct dd_function_table *functions)
{
   functions->ChooseTextureFormat = pcxChooseTextureFormat;
   functions->NewTextureObject = pcxNewTextureObject;
   functions->DeleteTexture = pcxDeleteTexture;
   functions->MapTextureImage = pcxMapTextureImage;
   functions->AllocTextureImageBuffer = pcxAllocTextureImageBuffer;
   functions->GenerateMipmap = _mesa_generate_mipmap;
}
