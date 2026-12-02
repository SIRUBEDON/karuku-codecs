/* Small image-only codec. No filesystem, audio/video formats or FFmpeg. */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <math.h>
#include <malloc.h>
#include <webp/encode.h>
#include <webp/mux.h>
#include <webp/demux.h>
#include <libdeflate.h>
/* Internal headers of the pinned libwebp 1.6.0: the predictors of the ALPH chunk and the encoder's guess of the best one. */
#include "src/dsp/dsp.h"
#include "src/utils/filters_utils.h"
#ifdef __wasm_simd128__
#include <wasm_simd128.h>
#endif

/* The heap stops at 1 GiB (MAXIMUM_MEMORY): nothing larger can be a real buffer. */
#define KW_MOST_BYTES ((uint64_t)1 << 30)

static uint8_t *result;
static size_t result_size;
static void clear_result(void) { free(result); result = NULL; result_size = 0; }
uint8_t *kw_result(void) { return result; }
size_t kw_result_size(void) { return result_size; }
void kw_clear_result(void) { clear_result(); }
/* malloc(count * size), or NULL when that could not exist in this heap: the product never wraps the 32-bit size_t. */
static void *alloc_array(uint64_t count, uint64_t size) {
  return count && size && count <= KW_MOST_BYTES / size ? malloc((size_t)(count * size)) : NULL;
}
/* Bytes malloc holds right now: a test compares it around a call to prove that no path, a failing one included, leaks. */
size_t kw_allocated(void) { return (size_t)mallinfo().uordblks; }

/* ---- WebP options ---------------------------------------------------------------------------------------------------
 * kw_webp_ex and kw_anim_add_ex read a block of KW_SLOTS int32 slots. OPTIONS.webp in scripts/lab/image-core-v2.mjs
 * mirrors this table and refuses a core whose kw_version() differs: bump KW_VERSION whenever a slot moves, is added or
 * changes meaning. A NULL block means the defaults below, which are what kw_webp has always encoded with. A value
 * outside its range fails the call; nothing is clamped. "keep" (-1) leaves what WebPConfigPreset set for the preset.
 * use_delta_palette is not here: libwebp 1.6.0 reserves the field and never reads it.
 * Versions: 1 this table; 2 the same table plus the animation kernels (kw_steady, kw_zero_transparent, kw_planner_*). */
#define KW_VERSION 2
enum {
  KW_QUALITY,            /*  0  IEEE-754 float32 bits, 0..100; the effort when lossless */
  KW_LOSSLESS,           /*  1  0 lossy, 1 lossless */
  KW_METHOD,             /*  2  0 fastest .. 6 smallest */
  KW_EXACT,              /*  3  1 keeps the RGB under alpha 0, 0 lets libwebp overwrite it */
  KW_SHARP_YUV,          /*  4  use_sharp_yuv: slower, sharper RGB to YUV 4:2:0 (lossy) */
  KW_ALPHA_QUALITY,      /*  5  below 100 the alpha levels are reduced (lossy) */
  KW_ALPHA_FILTER,       /*  6  alpha_filtering: 0 none, 1 fast, 2 best (lossy) */
  KW_ALPHA_COMPRESSION,  /*  7  0 raw alpha, 1 lossless-coded alpha (lossy) */
  KW_NEAR_LOSSLESS,      /*  8  below 100 pixels are adjusted to compress better (lossless; its predictor skips it at exact 1) */
  KW_PRESET,             /*  9  WebPPreset: 0 default, 1 picture, 2 photo, 3 drawing, 4 icon, 5 text */
  KW_IMAGE_HINT,         /* 10  -1 default, else WebPImageHint 0..3; 1.6.0 only sizes a buffer with it */
  KW_SNS_STRENGTH,       /* 11  -1 keep, 0..100 */
  KW_FILTER_STRENGTH,    /* 12  -1 keep, 0..100 */
  KW_FILTER_SHARPNESS,   /* 13  -1 keep, 0..7 */
  KW_SEGMENTS,           /* 14  -1 keep, 1..4 */
  KW_PASS,               /* 15  -1 keep, 1..10 */
  KW_AUTOFILTER,         /* 16  -1 keep, 0/1 */
  KW_ALPHA_APART,        /* 17  1 codes the alpha plane apart from the colour, see webp_alpha_apart (lossy stills) */
  KW_ALPHA_METHOD,       /* 18  method of that alpha coder; -1 the picture's method, 5 when that is 6 */
  KW_ALPHA_EFFORT,       /* 19  its lossless quality; -1 is 8 x alpha_method as libwebp does, 100 when method is 6 */
  KW_ALPHA_CARRIER,      /* 20  alpha of the picture that carries the plane: 1 opaque (kw_webp's), 0 as libwebp sets it */
  KW_FILTER_TYPE,        /* 21  -1 keep, 0 simple, 1 strong */
  KW_PREPROCESSING,      /* 22  -1 keep, else bits: 1 segment-smooth, 2 pseudo-random dithering, 4 sharp YUV */
  KW_TARGET_SIZE,        /* 23  0 off, else libwebp searches the quality for this many bytes over `pass` passes */
  KW_QMIN,               /* 24  lowest quality the encoder may use */
  KW_QMAX,               /* 25  highest quality the encoder may use */
  KW_SLOTS
};
static const struct { int32_t initial, least, most; } kw_slots[KW_SLOTS] = {
  [KW_QUALITY]           = { 0x42960000, INT32_MIN, INT32_MAX },  /* 75.0f; the float itself is checked in config_ex */
  [KW_LOSSLESS]          = { 0, 0, 1 },
  [KW_METHOD]            = { 4, 0, 6 },
  [KW_EXACT]             = { 1, 0, 1 },
  [KW_SHARP_YUV]         = { 0, 0, 1 },
  [KW_ALPHA_QUALITY]     = { 100, 0, 100 },
  [KW_ALPHA_FILTER]      = { 1, 0, 2 },
  [KW_ALPHA_COMPRESSION] = { 1, 0, 1 },
  [KW_NEAR_LOSSLESS]     = { 100, 0, 100 },
  [KW_PRESET]            = { 0, 0, 5 },
  [KW_IMAGE_HINT]        = { -1, -1, 3 },
  [KW_SNS_STRENGTH]      = { -1, -1, 100 },
  [KW_FILTER_STRENGTH]   = { -1, -1, 100 },
  [KW_FILTER_SHARPNESS]  = { -1, -1, 7 },
  [KW_SEGMENTS]          = { -1, -1, 4 },
  [KW_PASS]              = { -1, -1, 10 },
  [KW_AUTOFILTER]        = { -1, -1, 1 },
  [KW_ALPHA_APART]       = { 0, 0, 1 },
  [KW_ALPHA_METHOD]      = { -1, -1, 6 },
  [KW_ALPHA_EFFORT]      = { -1, -1, 100 },
  [KW_ALPHA_CARRIER]     = { 1, 0, 1 },
  [KW_FILTER_TYPE]       = { -1, -1, 1 },
  [KW_PREPROCESSING]     = { -1, -1, 7 },
  [KW_TARGET_SIZE]       = { 0, 0, INT32_MAX },
  [KW_QMIN]              = { 0, 0, 100 },
  [KW_QMAX]              = { 100, 0, 100 },
};
int kw_version(void) { return KW_VERSION; }
/* The default block (when `slots` is not NULL) and the number of slots, so the JS mirror can be checked against this file. */
int kw_webp_defaults(int32_t *slots) {
  if (slots) for (int i = 0; i < KW_SLOTS; i++) slots[i] = kw_slots[i].initial;
  return KW_SLOTS;
}

static int config_for(WebPConfig *config, float quality, int lossless, int method) {
  if (!WebPConfigPreset(config, WEBP_PRESET_DEFAULT, quality)) return 0;
  config->lossless = !!lossless;
  config->method = method;
  config->exact = 1;
  config->thread_level = 0;
  return WebPValidateConfig(config);
}
/* Copies the block (or the defaults) into `o` and builds its config; 0 for any value libwebp or the table rejects. */
static int config_ex(WebPConfig *config, int32_t *o, const int32_t *options) {
  float quality;
  if (options) memcpy(o, options, sizeof(int32_t) * KW_SLOTS);
  else kw_webp_defaults(o);
  memcpy(&quality, &o[KW_QUALITY], sizeof(quality));
  if (!(quality >= 0 && quality <= 100)) return 0;  /* written so that NaN fails too: WebPValidateConfig lets it through */
  for (int i = KW_QUALITY + 1; i < KW_SLOTS; i++) if (o[i] < kw_slots[i].least || o[i] > kw_slots[i].most) return 0;
  if (!WebPConfigPreset(config, (WebPPreset)o[KW_PRESET], quality)) return 0;
  config->lossless = o[KW_LOSSLESS];
  config->method = o[KW_METHOD];
  config->exact = o[KW_EXACT];
  config->thread_level = 0;
  config->use_sharp_yuv = o[KW_SHARP_YUV];
  config->alpha_quality = o[KW_ALPHA_QUALITY];
  config->alpha_filtering = o[KW_ALPHA_FILTER];
  config->alpha_compression = o[KW_ALPHA_COMPRESSION];
  config->near_lossless = o[KW_NEAR_LOSSLESS];
  config->target_size = o[KW_TARGET_SIZE];
  config->qmin = o[KW_QMIN];
  config->qmax = o[KW_QMAX];
  if (o[KW_IMAGE_HINT] >= 0) config->image_hint = (WebPImageHint)o[KW_IMAGE_HINT];
  if (o[KW_SNS_STRENGTH] >= 0) config->sns_strength = o[KW_SNS_STRENGTH];
  if (o[KW_FILTER_STRENGTH] >= 0) config->filter_strength = o[KW_FILTER_STRENGTH];
  if (o[KW_FILTER_SHARPNESS] >= 0) config->filter_sharpness = o[KW_FILTER_SHARPNESS];
  if (o[KW_SEGMENTS] >= 0) config->segments = o[KW_SEGMENTS];
  if (o[KW_PASS] >= 0) config->pass = o[KW_PASS];
  if (o[KW_AUTOFILTER] >= 0) config->autofilter = o[KW_AUTOFILTER];
  if (o[KW_FILTER_TYPE] >= 0) config->filter_type = o[KW_FILTER_TYPE];
  if (o[KW_PREPROCESSING] >= 0) config->preprocessing = o[KW_PREPROCESSING];
  return WebPValidateConfig(config);
}

/* ---- WebP stills ---------------------------------------------------------------------------------------------------- */
/* `stride` bytes separate the rows, so a rectangle of a larger canvas is encoded where it lies. libwebp copies the
 * pixels on import: the caller's are never modified, whatever `exact` is. */
static int encode_rgba(const WebPConfig *config, const uint8_t *rgba, int stride, int width, int height, WebPMemoryWriter *writer) {
  WebPPicture picture;
  WebPMemoryWriterInit(writer);
  if (!WebPPictureInit(&picture)) return 0;
  picture.width = width; picture.height = height; picture.use_argb = 1;
  picture.writer = WebPMemoryWrite; picture.custom_ptr = writer;
  int ok = WebPPictureImportRGBA(&picture, rgba, stride) && WebPEncode(config, &picture);
  if (!ok) WebPMemoryWriterClear(writer);
  WebPPictureFree(&picture);
  return ok;
}
static size_t get32(const uint8_t *at) { return at[0] | at[1] << 8 | at[2] << 16 | (size_t)at[3] << 24; }
static void put32(uint8_t *at, size_t value) { at[0] = value; at[1] = value >> 8; at[2] = value >> 16; at[3] = value >> 24; }
// The whole chunk (header and padding) tagged `tag` in a RIFF WebP, or NULL.
static const uint8_t *find_chunk(const uint8_t *data, size_t size, const char *tag, size_t *length) {
  for (size_t at = 12; at + 8 <= size;) {
    size_t body = get32(data + at + 4), whole = 8 + body + (body & 1);
    if (whole > size - at) return NULL;
    if (!memcmp(data + at, tag, 4)) { *length = whole; return data + at; }
    at += whole;
  }
  return NULL;
}

/* How webp_alpha_apart codes the alpha plane. */
typedef struct {
  int method; float effort;  /* of the lossless coder; libwebp derives both from the picture's method */
  int filter;                /* as WebPConfig.alpha_filtering: 0 none, 1 fast, 2 best */
  int opaque;                /* alpha of the carrier picture: 255, or 0 as libwebp sets it */
  int always;                /* keep the coded stream even where the raw plane is smaller, as kw_webp always did */
} AlphaPlan;
/* The filters libwebp's GetFilterMap (alpha_enc.c) would try for this plane, as a bit set. */
static unsigned alpha_filters(const uint8_t *plane, int width, int height, const AlphaPlan *plan) {
  if (plan->filter == 0) return 1u << WEBP_FILTER_NONE;
  if (plan->filter == 2) return (1u << WEBP_FILTER_LAST) - 1;
  uint8_t seen[256] = { 0 };
  int levels = 0;
  for (size_t i = 0, pixels = (size_t)width * height; i < pixels; i++) seen[plane[i]] = 1;
  for (int i = 0; i < 256; i++) levels += seen[i];
  unsigned tries = 1u << (levels <= 16 ? WEBP_FILTER_NONE : WebPEstimateBestFilter(plane, width, height, width));
  if (plan->method > 3 || levels > 192) tries |= 1u << WEBP_FILTER_NONE;
  return tries;
}
/* One (filtered) alpha plane as libwebp's EncodeLossless codes it: the green of a lossless picture whose other
 * channels are constant. `stream` is the VP8L image stream behind the 5-byte header, inside `writer`. */
static int alpha_stream(const uint8_t *plane, int width, int height, const AlphaPlan *plan, WebPMemoryWriter *writer, const uint8_t **stream, size_t *size) {
  WebPConfig config;
  WebPPicture picture;
  WebPMemoryWriterInit(writer);
  /* A fresh config, never the picture's: its near_lossless or preset must not reach the alpha. */
  if (!config_for(&config, plan->effort, 1, plan->method) || !WebPPictureInit(&picture)) return 0;
  picture.width = width; picture.height = height; picture.use_argb = 1;
  picture.writer = WebPMemoryWrite; picture.custom_ptr = writer;
  /* Decoders read the green only. libwebp leaves the carrier's alpha at 0; opaque is what kw_webp has always written.
   * Measured: up to 24% fewer ALPH bytes on smooth synthetic planes at method 1-2 without the best filter, within a
   * few percent either way elsewhere, 0.2% on the hard-edged alpha of the bench fixture. */
  const uint32_t carrier = plan->opaque ? 0xff000000u : 0;
  int ok = WebPPictureAlloc(&picture);
  if (ok) {
    for (int y = 0; y < height; y++) {
      uint32_t *row = picture.argb + (size_t)y * picture.argb_stride;
      for (int x = 0; x < width; x++) row[x] = carrier | (uint32_t)plane[(size_t)y * width + x] << 8;
    }
    ok = WebPEncode(&config, &picture);
  }
  WebPPictureFree(&picture);
  size_t whole;
  const uint8_t *vp8l = ok ? find_chunk(writer->mem, writer->size, "VP8L", &whole) : NULL;
  if (!vp8l || get32(vp8l + 4) <= 5 || vp8l[8] != 0x2f) { WebPMemoryWriterClear(writer); return 0; }
  *stream = vp8l + 8 + 5; *size = get32(vp8l + 4) - 5;
  return 1;
}
/* A lossy picture whose alpha plane is coded here instead of inside WebPEncode. libwebp ties the lossless alpha effort
 * to `method`; at 6 its search (VP8L quality 100, effort 6) takes 5-40x the colour encode. The colour is encoded with
 * raw alpha, then that ALPH chunk (the plane, already level-reduced when alpha_quality < 100) is replaced by the plane
 * coded as libwebp does it internally, at the plan's own method and effort: same filter choice, same "raw when it does
 * not shrink" rule. With the picture's method, 8 x method and libwebp's carrier this gives libwebp's own bytes. Exact
 * alpha (at alpha_quality 100) either way. */
static int webp_alpha_apart(const WebPConfig *base, const AlphaPlan *plan, const uint8_t *rgba, int stride, int width, int height) {
  WebPConfig config = *base;
  WebPMemoryWriter colour;
  config.alpha_compression = 0;
  if (!encode_rgba(&config, rgba, stride, width, height, &colour)) return 0;
  size_t vp8x_size, vp8_size, alph_size, pixels = (size_t)width * height;
  const uint8_t *vp8x = find_chunk(colour.mem, colour.size, "VP8X", &vp8x_size), *vp8 = find_chunk(colour.mem, colour.size, "VP8 ", &vp8_size),
    *alph = find_chunk(colour.mem, colour.size, "ALPH", &alph_size);
  if (!vp8x || !alph) { result = colour.mem; result_size = colour.size; return 1; }  /* opaque: a plain lossy WebP */
  /* The raw chunk is one header byte (bits 4-5: level reduction was applied) and the unfiltered plane. */
  int ok = vp8 && get32(alph + 4) == 1 + pixels && !(alph[8] & 0x0f);
  const uint8_t *plane = alph + 9;
  const unsigned tries = ok ? alpha_filters(plane, width, height, plan) : 0;
  uint8_t *filtered = tries >> 1 ? malloc(pixels) : NULL, *best = NULL;
  size_t best_size = 0;
  if (tries >> 1) { ok = filtered != NULL; VP8FiltersInit(); }
  for (int filter = WEBP_FILTER_NONE; ok && filter < WEBP_FILTER_LAST; filter++) {
    if (!(tries >> filter & 1)) continue;
    const uint8_t *source = plane, *stream;
    WebPMemoryWriter coded;
    size_t size;
    if (filter) { WebPFilters[filter](plane, width, height, width, filtered); source = filtered; }
    ok = alpha_stream(source, width, height, plan, &coded, &stream, &size);
    if (!ok) break;
    const int raw = !plan->always && size > pixels;
    const size_t body = 1 + (raw ? pixels : size);
    if (!best || body < best_size) {  /* ties keep the earlier filter, as libwebp does */
      uint8_t *chunk = malloc(body);
      if (chunk) {
        chunk[0] = (uint8_t)((raw ? 0 : 1) | filter << 2 | (alph[8] & 0x30));
        memcpy(chunk + 1, raw ? source : stream, body - 1);
        free(best); best = chunk; best_size = body;
      } else ok = 0;
    }
    WebPMemoryWriterClear(&coded);
  }
  const size_t total = 12 + vp8x_size + 8 + best_size + (best_size & 1) + vp8_size;
  uint8_t *out = ok ? malloc(total) : NULL, *at = out;
  if (out) {
    memcpy(at, "RIFF", 4); put32(at + 4, total - 8); memcpy(at + 8, "WEBP", 4); at += 12;
    memcpy(at, vp8x, vp8x_size); at += vp8x_size;
    memcpy(at, "ALPH", 4); put32(at + 4, best_size); memcpy(at + 8, best, best_size); at += 8 + best_size;
    if (best_size & 1) *at++ = 0;
    memcpy(at, vp8, vp8_size);
    result = out; result_size = total;
  }
  free(filtered); free(best);
  WebPMemoryWriterClear(&colour);
  return out != NULL;
}

int kw_webp(const uint8_t *rgba, int width, int height, float quality, int lossless, int method) {
  WebPConfig config;
  WebPMemoryWriter writer;
  clear_result();
  if (!lossless && method == 6) {
    /* The alpha plane as the green of an opaque lossless picture at method 5 quality 100 (nearly the bytes of 6). */
    static const AlphaPlan thorough = { 5, 100, 0, 1, 1 };
    return config_for(&config, quality, 0, 6) && webp_alpha_apart(&config, &thorough, rgba, width * 4, width, height);
  }
  if (!config_for(&config, quality, lossless, method) || !encode_rgba(&config, rgba, width * 4, width, height, &writer)) return 0;
  result = writer.mem; result_size = writer.size;
  return 1;
}
/* kw_webp with the whole options block, on a picture whose rows are `stride` bytes apart. */
int kw_webp_ex(const uint8_t *rgba, int stride, int width, int height, const int32_t *options) {
  int32_t o[KW_SLOTS];
  WebPConfig config;
  WebPMemoryWriter writer;
  clear_result();
  if (!rgba || width < 1 || height < 1 || width > WEBP_MAX_DIMENSION || height > WEBP_MAX_DIMENSION || stride < width * 4) return 0;
  if (!config_ex(&config, o, options)) return 0;
  if (o[KW_ALPHA_APART] && !config.lossless && config.alpha_compression) {
    AlphaPlan plan = { o[KW_ALPHA_METHOD] >= 0 ? o[KW_ALPHA_METHOD] : config.method == 6 ? 5 : config.method, 0, config.alpha_filtering, o[KW_ALPHA_CARRIER], 0 };
    plan.effort = (float)(o[KW_ALPHA_EFFORT] >= 0 ? o[KW_ALPHA_EFFORT] : config.method == 6 ? 100 : 8 * plan.method);
    return webp_alpha_apart(&config, &plan, rgba, stride, width, height);
  }
  if (!encode_rgba(&config, rgba, stride, width, height, &writer)) return 0;
  result = writer.mem; result_size = writer.size;
  return 1;
}

/* ---- WebP animation ------------------------------------------------------------------------------------------------- */
typedef struct { WebPAnimEncoder *encoder; int timestamp; int width; int height; } Animation;
/* Options block of kw_anim_new_ex (NULL = all 0, libwebp's defaults). minimize_size tries every candidate per frame and
 * turns key frames off; kmin/kmax bound the distance between key frames (kmax 0: none, 1: every frame); allow_mixed
 * lets each frame be lossy or lossless, whichever is smaller. */
enum { KW_ANIM_MINIMIZE_SIZE, KW_ANIM_KMIN, KW_ANIM_KMAX, KW_ANIM_ALLOW_MIXED, KW_ANIM_SLOTS };
Animation *kw_anim_new_ex(int width, int height, int plays, const int32_t *options) {
  WebPAnimEncoderOptions settings;
  if (width < 1 || height < 1 || !WebPAnimEncoderOptionsInit(&settings)) return NULL;
  settings.anim_params.loop_count = plays;
  settings.anim_params.bgcolor = 0;
  if (options) {
    /* Negative distances would overflow libwebp's kmax - kmin. */
    if ((options[KW_ANIM_MINIMIZE_SIZE] & ~1) || (options[KW_ANIM_ALLOW_MIXED] & ~1) || options[KW_ANIM_KMIN] < 0 || options[KW_ANIM_KMAX] < 0) return NULL;
    settings.minimize_size = options[KW_ANIM_MINIMIZE_SIZE];
    settings.kmin = options[KW_ANIM_KMIN];
    settings.kmax = options[KW_ANIM_KMAX];
    settings.allow_mixed = options[KW_ANIM_ALLOW_MIXED];
  }
  Animation *animation = calloc(1, sizeof(*animation));
  if (!animation) return NULL;
  animation->encoder = WebPAnimEncoderNew(width, height, &settings);
  if (!animation->encoder) { free(animation); return NULL; }
  animation->width = width; animation->height = height;
  return animation;
}
Animation *kw_anim_new(int width, int height, int plays) { return kw_anim_new_ex(width, height, plays, NULL); }
static int anim_add(Animation *animation, const uint8_t *rgba, int duration, const WebPConfig *config) {
  WebPPicture picture;
  if (!WebPPictureInit(&picture)) return 0;
  picture.width = animation->width; picture.height = animation->height; picture.use_argb = 1;
  int ok = WebPPictureImportRGBA(&picture, rgba, picture.width * 4) &&
    WebPAnimEncoderAdd(animation->encoder, &picture, animation->timestamp, config);
  WebPPictureFree(&picture);
  if (ok) animation->timestamp += duration;
  return ok;
}
int kw_anim_add(Animation *animation, const uint8_t *rgba, int duration, float quality, int lossless, int method) {
  if (!animation || duration < 1 || duration > INT_MAX - animation->timestamp) return 0;
  WebPConfig config;
  return config_for(&config, quality, lossless, method) && anim_add(animation, rgba, duration, &config);
}
/* kw_anim_add with the options block of kw_webp_ex. WebPAnimEncoder encodes the frame rectangles itself, so the
 * alpha_apart slots do nothing here; with blending it also switches a lossy frame's loop filter off. */
int kw_anim_add_ex(Animation *animation, const uint8_t *rgba, int duration, const int32_t *options) {
  int32_t o[KW_SLOTS];
  WebPConfig config;
  if (!animation || !rgba || duration < 1 || duration > INT_MAX - animation->timestamp) return 0;
  return config_ex(&config, o, options) && anim_add(animation, rgba, duration, &config);
}
int kw_anim_finish(Animation *animation) {
  clear_result();
  if (!animation || !WebPAnimEncoderAdd(animation->encoder, NULL, animation->timestamp, NULL)) return 0;
  WebPData data;
  WebPDataInit(&data);
  if (!WebPAnimEncoderAssemble(animation->encoder, &data)) return 0;
  result = (uint8_t *)data.bytes; result_size = data.size;
  return 1;
}
void kw_anim_delete(Animation *animation) {
  if (animation) { WebPAnimEncoderDelete(animation->encoder); free(animation); }
}

/* ---- zlib ----------------------------------------------------------------------------------------------------------- */
int kw_zlib(const uint8_t *data, size_t size, int level) {
  clear_result();
  struct libdeflate_compressor *compressor = libdeflate_alloc_compressor(level);
  if (!compressor) return 0;
  size_t bound = libdeflate_zlib_compress_bound(compressor, size);
  result = malloc(bound);
  if (result) result_size = libdeflate_zlib_compress(compressor, data, size, result, bound);
  libdeflate_free_compressor(compressor);
  if (!result_size) { clear_result(); return 0; }
  return 1;
}
/* A zlib stream expanded into the result buffer. Fails unless the stream is intact (Adler-32 included) and holds
 * exactly `expected` bytes: libdeflate reports a short or a long output when it is given no place for the real size. */
int kw_inflate(const uint8_t *data, size_t size, size_t expected) {
  clear_result();
  if (!data || expected > KW_MOST_BYTES) return 0;
  struct libdeflate_decompressor *decompressor = libdeflate_alloc_decompressor();
  uint8_t *out = decompressor ? malloc(expected ? expected : 1) : NULL;
  int ok = out && libdeflate_zlib_decompress(decompressor, data, size, out, expected, NULL) == LIBDEFLATE_SUCCESS;
  libdeflate_free_decompressor(decompressor);
  if (!ok) { free(out); return 0; }
  result = out; result_size = expected;
  return 1;
}

/* ---- PNG filtering -------------------------------------------------------------------------------------------------- */
/* PNG Sub filtering: 16 channel bytes (four RGBA pixels) per Wasm instruction. */
void kw_sub(const uint8_t *rgba, uint8_t *rows, int width, int height) {
  size_t stride = (size_t)width * 4;
  for (int y = 0; y < height; y++) {
    const uint8_t *source = rgba + y * stride;
    uint8_t *destination = rows + y * (stride + 1);
    *destination++ = 1;
    size_t x = 0;
#ifdef __wasm_simd128__
    if (stride >= 16) {
      v128_t current = wasm_v128_load(source);
      v128_t previous = wasm_i8x16_shuffle(wasm_i8x16_splat(0), current,
        12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27);
      wasm_v128_store(destination, wasm_i8x16_sub(current, previous));
      x = 16;
      for (; x + 16 <= stride; x += 16)
        wasm_v128_store(destination + x, wasm_i8x16_sub(wasm_v128_load(source + x), wasm_v128_load(source + x - 4)));
    }
#endif
    for (; x < stride; x++) destination[x] = source[x] - (x >= 4 ? source[x - 4] : 0);
  }
}

/* PNG filtering of 8-bit RGBA rows, matching png.js filterRows byte for byte (bpp 4, row 0 sees a zero row).
 * mode 0-4: that filter on every row; 5: adaptive, each band of 4 rows uses the filter picked for the band's first
 * row (smallest sum of |signed byte|, ties to the lower type). Writes rows [from, to) with their filter bytes. */
#define KW_BAND 4
static inline unsigned kw_abs(uint8_t v) { return v < 128 ? v : 256 - v; }
static inline uint8_t kw_paeth(int a, int b, int c) {
  int pa = b - c, pb = a - c, pc = pa + pb;
  if (pa < 0) pa = -pa;
  if (pb < 0) pb = -pb;
  if (pc < 0) pc = -pc;
  return pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
}
static int kw_pick(const uint8_t *cur, const uint8_t *up, size_t stride) {
  unsigned none = 0, sub = 0, upSum = 0, avg = 0, pth = 0;
  for (size_t x = 0; x < 4 && x < stride; x++) {
    uint8_t v = cur[x], b = up[x];
    none += kw_abs(v); sub += kw_abs(v); upSum += kw_abs(v - b); avg += kw_abs(v - (b >> 1)); pth += kw_abs(v - b);
  }
  for (size_t x = 4; x < stride; x++) {
    uint8_t v = cur[x], b = up[x], a = cur[x - 4], c = up[x - 4];
    none += kw_abs(v); sub += kw_abs(v - a); upSum += kw_abs(v - b); avg += kw_abs(v - ((a + b) >> 1));
    pth += kw_abs(v - kw_paeth(a, b, c));
  }
  int type = 0;
  unsigned best = none;
  if (sub < best) { type = 1; best = sub; }
  if (upSum < best) { type = 2; best = upSum; }
  if (avg < best) { type = 3; best = avg; }
  if (pth < best) type = 4;
  return type;
}
static void kw_filter_row(const uint8_t *cur, const uint8_t *up, size_t stride, int type, uint8_t *o) {
  size_t x = 0, head = stride < 4 ? stride : 4;
  if (type == 0) { memcpy(o, cur, stride); return; }
  if (type == 2) {
#ifdef __wasm_simd128__
    for (; x + 16 <= stride; x += 16) wasm_v128_store(o + x, wasm_i8x16_sub(wasm_v128_load(cur + x), wasm_v128_load(up + x)));
#endif
    for (; x < stride; x++) o[x] = cur[x] - up[x];
    return;
  }
  if (type == 1) {
    for (; x < head; x++) o[x] = cur[x];
#ifdef __wasm_simd128__
    for (; x + 16 <= stride; x += 16) wasm_v128_store(o + x, wasm_i8x16_sub(wasm_v128_load(cur + x), wasm_v128_load(cur + x - 4)));
#endif
    for (; x < stride; x++) o[x] = cur[x] - cur[x - 4];
    return;
  }
  if (type == 3) {
    for (; x < head; x++) o[x] = cur[x] - (up[x] >> 1);
    for (; x < stride; x++) o[x] = cur[x] - ((cur[x - 4] + up[x]) >> 1);
    return;
  }
  for (; x < head; x++) o[x] = cur[x] - up[x];
  for (; x < stride; x++) o[x] = cur[x] - kw_paeth(cur[x - 4], up[x], up[x - 4]);
}
int kw_filter(const uint8_t *rgba, uint8_t *rows, int width, int height, int mode, int from, int to) {
  if (width < 1 || height < 1 || mode < 0 || mode > 5 || from < 0 || to > height || from > to) return 0;
  size_t stride = (size_t)width * 4;
  uint8_t *zero = calloc(1, stride);
  if (!zero) return 0;
  int type = mode;
  for (int y = from; y < to; y++) {
    const uint8_t *cur = rgba + y * stride, *up = y ? cur - stride : zero;
    if (mode == 5 && (y == from || y % KW_BAND == 0)) {
      int first = y - y % KW_BAND;
      const uint8_t *row = rgba + first * stride;
      type = kw_pick(row, first ? row - stride : zero, stride);
    }
    uint8_t *out = rows + (size_t)(y - from) * (stride + 1);
    *out = type;
    kw_filter_row(cur, up, stride, type, out + 1);
  }
  free(zero);
  return 1;
}
/* The whole zlib PNG stream with a filter mode (see kw_filter) at a libdeflate level, in the result buffer. */
int kw_png(const uint8_t *rgba, int width, int height, int mode, int level) {
  clear_result();
  if (width < 1 || height < 1) return 0;
  size_t size = ((size_t)width * 4 + 1) * height;
  uint8_t *rows = malloc(size);
  if (!rows) return 0;
  int ok = kw_filter(rgba, rows, width, height, mode, 0, height) && kw_zlib(rows, size, level);
  free(rows);
  return ok;
}

/* ---- Comparing pictures --------------------------------------------------------------------------------------------- */
int kw_equal(const uint8_t *a, const uint8_t *b, size_t size) {
  size_t i = 0;
#ifdef __wasm_simd128__
  for (; i + 16 <= size; i += 16)
    if (!wasm_i8x16_all_true(wasm_i8x16_eq(wasm_v128_load(a + i), wasm_v128_load(b + i)))) return 0;
#endif
  return !memcmp(a + i, b + i, size - i);
}
/* The first pixel of a row that differs in [0, limit), or `limit`: four pixels per compare, one mask bit per pixel. */
static int first_difference(const uint8_t *a, const uint8_t *b, int limit) {
  int x = 0;
#ifdef __wasm_simd128__
  for (; x + 4 <= limit; x += 4) {
    const int mask = wasm_i32x4_bitmask(wasm_i32x4_ne(wasm_v128_load(a + (size_t)x * 4), wasm_v128_load(b + (size_t)x * 4)));
    if (mask) return x + __builtin_ctz(mask);
  }
#endif
  for (; x < limit; x++) if (memcmp(a + (size_t)x * 4, b + (size_t)x * 4, 4)) return x;
  return limit;
}
/* The last pixel of a row that differs in [from, width), or `from - 1`. */
static int last_difference(const uint8_t *a, const uint8_t *b, int from, int width) {
  int x = width;
#ifdef __wasm_simd128__
  for (; x - 4 >= from; x -= 4) {
    const int mask = wasm_i32x4_bitmask(wasm_i32x4_ne(wasm_v128_load(a + (size_t)(x - 4) * 4), wasm_v128_load(b + (size_t)(x - 4) * 4)));
    if (mask) return x - 4 + 31 - __builtin_clz(mask);
  }
#endif
  for (; x > from; x--) if (memcmp(a + (size_t)(x - 1) * 4, b + (size_t)(x - 1) * 4, 4)) return x - 1;
  return from - 1;
}
/* The bounding box of the pixels whose four bytes differ between two RGBA pictures, as x, y, width, height in `out`.
 * Returns 1, 0 when the pictures are identical (the box is then all 0), or -1 for arguments that cannot be a picture.
 * Rows above and below the box are skipped whole; inside it a row is only read outside the columns already found. */
int kw_diff_rect(const uint8_t *a, const uint8_t *b, int width, int height, int32_t *out) {
  if (!a || !b || !out || width < 1 || height < 1 || (uint64_t)width * height > KW_MOST_BYTES / 4) return -1;
  const size_t stride = (size_t)width * 4;
  int top = 0, bottom = height - 1, left = width, right = -1;
  out[0] = out[1] = out[2] = out[3] = 0;
  while (top < height && kw_equal(a + top * stride, b + top * stride, stride)) top++;
  if (top == height) return 0;
  while (kw_equal(a + bottom * stride, b + bottom * stride, stride)) bottom--;  /* stops at `top` at the latest */
  for (int y = top; y <= bottom; y++) {
    left = first_difference(a + y * stride, b + y * stride, left);
    right = last_difference(a + y * stride, b + y * stride, right + 1, width);
  }
  out[0] = left; out[1] = top; out[2] = right - left + 1; out[3] = bottom - top + 1;
  return 1;
}

/* ---- Animation kernels ----------------------------------------------------------------------------------------------
 * The steps of the v2 animated WebP session that must run in frame order (src/media/v2/anim-kernels.js uses them when
 * the core has them). Each writes exactly the bytes of its JavaScript reference: frames.js steadyFrame and plan.js
 * createPlanner (which is itself held byte-equal to libwebp's WebPAnimEncoder, scripts/lab/PARITY.md). Pixels are
 * little-endian words: R | G << 8 | B << 16 | A << 24. */

/* steadyFrame in place: every 4x4 block of `rgba` whose bytes all lie within `tolerance` of `previous` becomes the
 * block of `previous`. -1 changes nothing, 255 freezes every block. */
int kw_steady(const uint8_t *previous, uint8_t *rgba, int width, int height, int tolerance) {
  if (!previous || !rgba || width < 1 || height < 1 || (uint64_t)width * height > KW_MOST_BYTES / 4 || tolerance < -1 || tolerance > 255) return 0;
  const size_t stride = (size_t)width * 4;
  if (tolerance < 0) return 1;
  if (tolerance == 255) { memcpy(rgba, previous, stride * height); return 1; }
  for (int by = 0; by < height; by += 4) {
    const int rows = height - by < 4 ? height - by : 4;
    const uint8_t *p = previous + by * stride;
    uint8_t *c = rgba + by * stride;
    int bx = 0;
#ifdef __wasm_simd128__
    /* A whole block row is 16 bytes: |p - c| per byte from two saturating subtractions, then what exceeds the tolerance. */
    const v128_t limit = wasm_u8x16_splat((uint8_t)tolerance);
    for (; bx + 4 <= width; bx += 4) {
      const size_t at = (size_t)bx * 4;
      v128_t over = wasm_i8x16_splat(0);
      for (int r = 0; r < rows; r++) {
        const v128_t a = wasm_v128_load(p + r * stride + at), b = wasm_v128_load(c + r * stride + at);
        over = wasm_v128_or(over, wasm_u8x16_sub_sat(wasm_v128_or(wasm_u8x16_sub_sat(a, b), wasm_u8x16_sub_sat(b, a)), limit));
      }
      if (wasm_v128_any_true(over)) continue;
      for (int r = 0; r < rows; r++) wasm_v128_store(c + r * stride + at, wasm_v128_load(p + r * stride + at));
    }
#endif
    for (; bx < width; bx += 4) {
      const size_t at = (size_t)bx * 4, bytes = (size_t)(width - bx < 4 ? width - bx : 4) * 4;
      int still = 1;
      for (int r = 0; r < rows && still; r++)
        for (size_t i = 0; i < bytes; i++) {
          const int d = c[r * stride + at + i] - p[r * stride + at + i];
          if (d > tolerance || d < -tolerance) { still = 0; break; }
        }
      if (still) for (int r = 0; r < rows; r++) memcpy(c + r * stride + at, p + r * stride + at, bytes);
    }
  }
  return 1;
}

/* The RGB under alpha 0 set to 0, in place, over `pixels` whole pixels. The changed pixels are [span[0], span[1]) (both 0
 * when none changed), so the caller copies back only those. */
int kw_zero_transparent(uint8_t *rgba, size_t pixels, int32_t *span) {
  if (!rgba || !span || pixels > KW_MOST_BYTES / 4) return 0;
  uint32_t *word = (uint32_t *)rgba;
  size_t first = pixels, last = 0, i = 0;
#ifdef __wasm_simd128__
  const v128_t alpha = wasm_i32x4_splat((int32_t)0xff000000), zero = wasm_i32x4_splat(0);
  for (; i + 4 <= pixels; i += 4) {
    const v128_t v = wasm_v128_load(word + i);
    /* Lanes whose alpha is 0 but whose word is not: those change. */
    const v128_t clear = wasm_v128_andnot(wasm_i32x4_eq(wasm_v128_and(v, alpha), zero), wasm_i32x4_eq(v, zero));
    const int mask = wasm_i32x4_bitmask(clear);
    if (!mask) continue;
    wasm_v128_store(word + i, wasm_v128_andnot(v, clear));
    if (first == pixels) first = i + __builtin_ctz(mask);
    last = i + 32 - __builtin_clz(mask);
  }
#endif
  for (; i < pixels; i++) {
    const uint32_t v = word[i];
    if (v && v < 0x1000000u) { word[i] = 0; if (first == pixels) first = i; last = i + 1; }
  }
  span[0] = first == pixels ? 0 : (int32_t)first; span[1] = (int32_t)last;
  return 1;
}

/* plan.js createPlanner. One planner per animation part; its canvases live here between calls (core.js copies only the
 * current frame in and the rectangle out). The header is read by core.js as int32 slots: keep its order. */
typedef struct {
  int32_t skip, x, y, width, height, blend, dispose, index;  /* slots 0-7: the last result */
  uint32_t *input;      /* 8: where the caller writes the next frame */
  uint32_t *output;     /* 9: the last rectangle, rows packed */
  uint32_t *reference;  /* 10: plan.js `reference` */
  int canvas_width, canvas_height;
  int exact;       /* similarity is equality: lossless, or a limit below 0 */
  int limit;       /* PixelsAreSimilar: |dc| x alpha <= limit, capped at 255 x 255 */
  int lossless, dispose_background, previous, alpha_safe;
  int count;                            /* frames written so far */
  int has_previous; int px, py, pw, ph;  /* the last written rectangle */
  uint32_t *blocks;  /* the flattened 8x8 blocks of one frame: their colour, or KW_NOT_FLAT */
} Planner;
#define KW_NOT_FLAT 0xffffffffu  /* never a flattened colour: those have alpha 0 */
enum { KW_PLAN_EQUAL = 1, KW_PLAN_LOSSLESS = 2, KW_PLAN_DISPOSE = 4, KW_PLAN_PREVIOUS = 8, KW_PLAN_ALPHA_SAFE = 16 };

static inline int similar(uint32_t p, uint32_t q, int limit) {
  if (p == q) return 1;
  const int a = (int)(q >> 24);
  if ((int)(p >> 24) != a || limit < 0) return 0;
  const int dr = (int)(p & 255) - (int)(q & 255), dg = (int)(p >> 8 & 255) - (int)(q >> 8 & 255), db = (int)(p >> 16 & 255) - (int)(q >> 16 & 255);
  return (dr < 0 ? -dr : dr) * a <= limit && (dg < 0 ? -dg : dg) * a <= limit && (db < 0 ? -db : db) * a <= limit;
}
static inline int differs(const Planner *plan, uint32_t r, uint32_t q) { return plan->exact ? r != q : !similar(r, q, plan->limit); }
#ifdef __wasm_simd128__
/* Which of four pixels differ (bit per pixel): r is the canvas, q the frame. */
static inline int differs4(const Planner *plan, v128_t r, v128_t q) {
  const int unequal = wasm_i32x4_bitmask(wasm_i32x4_ne(r, q));
  if (!unequal || plan->exact) return unequal;
  /* |dc| x alpha of q per byte, widened to 16 bits; equal alpha makes the alpha lane 0, never over a limit >= 0. */
  const v128_t d = wasm_v128_or(wasm_u8x16_sub_sat(r, q), wasm_u8x16_sub_sat(q, r));
  const v128_t a = wasm_i8x16_shuffle(q, q, 3, 3, 3, 3, 7, 7, 7, 7, 11, 11, 11, 11, 15, 15, 15, 15);
  const v128_t limit = wasm_i16x8_splat((int16_t)plan->limit);
  const v128_t low = wasm_u16x8_gt(wasm_u16x8_extmul_low_u8x16(d, a), limit), high = wasm_u16x8_gt(wasm_u16x8_extmul_high_u8x16(d, a), limit);
  const int over = wasm_i64x2_bitmask(wasm_i64x2_ne(low, wasm_i64x2_splat(0))) | wasm_i64x2_bitmask(wasm_i64x2_ne(high, wasm_i64x2_splat(0))) << 2;
  return over | wasm_i32x4_bitmask(wasm_i32x4_ne(wasm_u32x4_shr(r, 24), wasm_u32x4_shr(q, 24)));
}
#endif
/* The first pixel in [from, to) of a frame row that differs from `canvas` (NULL: a cleared canvas), or -1. */
static int first_differing(const Planner *plan, const uint32_t *canvas, const uint32_t *row, int from, int to) {
  int x = from;
#ifdef __wasm_simd128__
  const v128_t zero = wasm_i32x4_splat(0);
  for (; x + 16 <= to; x += 16) {
    /* Sixteen equal pixels (the usual case) cost one test. */
    const v128_t q0 = wasm_v128_load(row + x), q1 = wasm_v128_load(row + x + 4), q2 = wasm_v128_load(row + x + 8), q3 = wasm_v128_load(row + x + 12);
    const v128_t r0 = canvas ? wasm_v128_load(canvas + x) : zero, r1 = canvas ? wasm_v128_load(canvas + x + 4) : zero,
      r2 = canvas ? wasm_v128_load(canvas + x + 8) : zero, r3 = canvas ? wasm_v128_load(canvas + x + 12) : zero;
    if (!wasm_v128_any_true(wasm_v128_or(wasm_v128_or(wasm_v128_xor(q0, r0), wasm_v128_xor(q1, r1)), wasm_v128_or(wasm_v128_xor(q2, r2), wasm_v128_xor(q3, r3))))) continue;
    int mask;
    if ((mask = differs4(plan, r0, q0))) return x + __builtin_ctz(mask);
    if ((mask = differs4(plan, r1, q1))) return x + 4 + __builtin_ctz(mask);
    if ((mask = differs4(plan, r2, q2))) return x + 8 + __builtin_ctz(mask);
    if ((mask = differs4(plan, r3, q3))) return x + 12 + __builtin_ctz(mask);
  }
  for (; x + 4 <= to; x += 4) {
    const int mask = differs4(plan, canvas ? wasm_v128_load(canvas + x) : zero, wasm_v128_load(row + x));
    if (mask) return x + __builtin_ctz(mask);
  }
#endif
  for (; x < to; x++) if (differs(plan, canvas ? canvas[x] : 0, row[x])) return x;
  return -1;
}
/* The last pixel in [from, to) that differs, or -1. */
static int last_differing(const Planner *plan, const uint32_t *canvas, const uint32_t *row, int from, int to) {
  int x = to;
#ifdef __wasm_simd128__
  const v128_t zero = wasm_i32x4_splat(0);
  for (; x - 4 >= from; x -= 4) {
    const int mask = differs4(plan, canvas ? wasm_v128_load(canvas + x - 4) : zero, wasm_v128_load(row + x - 4));
    if (mask) return x - 4 + 31 - __builtin_clz(mask);
  }
#endif
  for (; x > from; x--) if (differs(plan, canvas ? canvas[x - 1] : 0, row[x - 1])) return x - 1;
  return -1;
}
typedef struct { int min_x, max_x, min_y, max_y; } Box;
static void box_add(Box *box, int y, int first, int last) {
  if (first < 0) return;
  if (box->min_y < 0) box->min_y = y;
  box->max_y = y;
  if (first < box->min_x) box->min_x = first;
  if (last > box->max_x) box->max_x = last;
}
/* A row's first and last differing pixels against the canvas whose columns [zero_from, zero_to) are cleared. The last
 * is only looked for above `above` (the boxes it can still widen): a row whose last lies at or below gives `above`. */
static void row_span(const Planner *plan, const uint32_t *canvas, const uint32_t *row, int zero_from, int zero_to, int above, int *first, int *last) {
  const int width = plan->canvas_width;
  int f = first_differing(plan, canvas, row, 0, zero_from);
  if (f < 0) f = first_differing(plan, NULL, row, zero_from, zero_to);
  if (f < 0) f = first_differing(plan, canvas, row, zero_to, width);
  *first = f;
  if (f < 0) { *last = -1; return; }
  const int floor = f > above ? f : above + 1;
  int l = last_differing(plan, canvas, row, zero_to > floor ? zero_to : floor, width);
  if (l < 0 && zero_to > floor) l = last_differing(plan, NULL, row, zero_from > floor ? zero_from : floor, zero_to);
  if (l < 0 && zero_from > floor) l = last_differing(plan, canvas, row, floor, zero_from);
  *last = l < 0 ? above : l;
}

Planner *kw_planner_new(int width, int height, int flags, int limit) {
  if (width < 1 || height < 1 || (uint64_t)width * height > KW_MOST_BYTES / 4 || flags & ~31) return NULL;
  Planner *plan = calloc(1, sizeof(*plan));
  if (!plan) return NULL;
  const size_t pixels = (size_t)width * height;
  /* Starts fully transparent, as libwebp's prev_canvas and the decoder's canvas do. */
  plan->reference = calloc(pixels, 4);
  plan->input = malloc(pixels * 4);
  plan->blocks = alloc_array((uint64_t)(width / 8 + 1) * (height / 8 + 1), 4);
  if (!plan->reference || !plan->input || !plan->blocks) { free(plan->reference); free(plan->input); free(plan->blocks); free(plan); return NULL; }
  plan->canvas_width = width; plan->canvas_height = height;
  plan->lossless = !!(flags & KW_PLAN_LOSSLESS);
  plan->limit = limit < 0 ? -1 : limit > 255 * 255 ? 255 * 255 : limit;
  plan->exact = (flags & KW_PLAN_EQUAL) || plan->limit < 0;
  plan->dispose_background = !!(flags & KW_PLAN_DISPOSE);
  plan->previous = !!(flags & KW_PLAN_PREVIOUS);
  plan->alpha_safe = !!(flags & KW_PLAN_ALPHA_SAFE);
  return plan;
}
void kw_planner_delete(Planner *plan) {
  if (plan) { free(plan->reference); free(plan->input); free(plan->blocks); free(plan); }
}
static inline uint32_t blend_channel(uint32_t src, uint32_t dst, uint32_t sa, uint32_t dfa, uint32_t scale, int shift) {
  return ((((src >> shift) & 255) * sa + ((dst >> shift) & 255) * dfa) * scale) >> 24;  /* uint32 wrap, as JS >>> */
}
/* libwebp's anim_decode BlendPixelNonPremult (plan.js blendPixel). */
static uint32_t blend_pixel(uint32_t src, uint32_t dst) {
  const uint32_t sa = src >> 24;
  if (sa == 0) return dst;
  if (sa == 255) return src;
  const uint32_t da = dst >> 24, dfa = (da * (256 - sa)) >> 8, ba = sa + dfa, scale = (1u << 24) / ba;
  return blend_channel(src, dst, sa, dfa, scale, 0) | blend_channel(src, dst, sa, dfa, scale, 8) << 8 | blend_channel(src, dst, sa, dfa, scale, 16) << 16 | ba << 24;
}
/* The frame in plan->input planned against the canvas: 1, with the result in the header (skip, or the rectangle at
 * plan->output). Branches in plan.js order; see there for why each one is what it is. */
int kw_planner_next(Planner *plan) {
  if (!plan) return 0;
  const int width = plan->canvas_width, height = plan->canvas_height, first = plan->count == 0;
  const int both = !first && plan->dispose_background && plan->has_previous;
  uint32_t *ref = plan->reference, *cur = plan->input;
  Box none = { width, -1, -1, -1 }, bg = { width, -1, -1, -1 };
  for (int y = 0; y < height; y++) {
    const uint32_t *canvas = ref + (size_t)y * width, *row = cur + (size_t)y * width;
    int f, l;
    const int band = both && y >= plan->py && y < plan->py + plan->ph;
    /* Outside the previous rectangle's rows both boxes see the same row: one span serves both. */
    row_span(plan, canvas, row, 0, 0, band || !both ? none.max_x : (none.max_x < bg.max_x ? none.max_x : bg.max_x), &f, &l);
    box_add(&none, y, f, l);
    if (!both) continue;
    if (band) row_span(plan, canvas, row, plan->px, plan->px + plan->pw, bg.max_x, &f, &l);
    box_add(&bg, y, f, l);
  }
  int rx = 0, ry = 0, rw = 1, rh = 1, dispose = 0;
  if (none.min_y < 0) {
    /* The first frame cannot be skipped: libwebp writes a 1x1 rectangle at the origin. */
    if (!first) { plan->skip = 1; return 1; }
  } else { rx = none.min_x; ry = none.min_y; rw = none.max_x - none.min_x + 1; rh = none.max_y - none.min_y + 1; }
  /* SnapToEvenOffsets: ANMF stores offsets / 2. */
  rw += rx & 1; rh += ry & 1; rx &= ~1; ry &= ~1;
  if (both) {
    /* After a dispose the frame must still be written: an empty box is 1x1. Chosen only when strictly smaller. */
    int bx = 0, by = 0, bw = 1, bh = 1;
    if (bg.min_y >= 0) { bx = bg.min_x; by = bg.min_y; bw = bg.max_x - bg.min_x + 1; bh = bg.max_y - bg.min_y + 1; }
    bw += bx & 1; bh += by & 1; bx &= ~1; by &= ~1;
    if ((int64_t)bw * bh < (int64_t)rw * rh) {
      /* The canvas with the previous rectangle cleared is what every later step compares with, and what the bookkeeping
       * keeps in 'shown' mode ('previous' replaces it with the frame at the end): clear it now instead of copying it. */
      for (int y = plan->py; y < plan->py + plan->ph; y++) memset(ref + (size_t)y * width + plan->px, 0, (size_t)plan->pw * 4);
      rx = bx; ry = by; rw = bw; rh = bh; dispose = 1;
    }
  }
  /* The first frame is a key frame: never blended. Every pixel not opaque in the frame must match the canvas. */
  int blend = !first;
  for (int y = ry; blend && y < ry + rh; y++) {
    const uint32_t *canvas = ref + (size_t)y * width, *row = cur + (size_t)y * width;
    int x = rx;
#ifdef __wasm_simd128__
    const v128_t opaque = wasm_i32x4_splat((int32_t)0xff000000);
    for (; x + 4 <= rx + rw; x += 4) {
      const v128_t q = wasm_v128_load(row + x);
      const int translucent = wasm_i32x4_bitmask(wasm_i32x4_ne(wasm_v128_and(q, opaque), opaque));
      if (translucent && differs4(plan, wasm_v128_load(canvas + x), q) & translucent) { blend = 0; break; }
    }
#endif
    for (; blend && x < rx + rw; x++) if (row[x] >> 24 != 255 && differs(plan, canvas[x], row[x])) blend = 0;
  }
  /* FlattenSimilarBlocks (lossy): blocks on libwebp's grid, which starts at (offset + 8) & ~7; a block whose 64 canvas
   * pixels are opaque and similar becomes transparent in the canvas's average colour. Decided before anything moves. */
  const int fx0 = (rx + 8) & ~7, fx1 = (rx + rw) & ~7, fy0 = (ry + 8) & ~7, fy1 = (ry + rh) & ~7;
  const int across = blend && !plan->lossless && fx1 > fx0 ? (fx1 - fx0) / 8 : 0, down = across && fy1 > fy0 ? (fy1 - fy0) / 8 : 0;
  for (int j = 0; j < down; j++) for (int i = 0; i < across; i++) {
    uint32_t r = 0, g = 0, b = 0, colour = 0;
    int flat = 1;
    for (int y = fy0 + j * 8; flat && y < fy0 + j * 8 + 8; y++)
      for (int x = fx0 + i * 8; x < fx0 + i * 8 + 8; x++) {
        const uint32_t p = ref[(size_t)y * width + x];
        if (p >> 24 != 255 || !similar(p, cur[(size_t)y * width + x], plan->exact ? -1 : plan->limit)) { flat = 0; break; }
        r += p & 255; g += p >> 8 & 255; b += p >> 16 & 255;
      }
    if (flat) colour = (r >> 6) | (g >> 6) << 8 | (b >> 6) << 16;
    plan->blocks[j * across + i] = flat ? colour : KW_NOT_FLAT;
  }
  /* The rectangle, packed in place: row y of it goes to y * rw, never after the pixel being read (rw <= width), so
   * the frame ('shown') or the old canvas ('previous') holds it without a third buffer. The bookkeeping goes along. */
  uint32_t *out = plan->previous ? ref : cur;
  for (int y = 0, k = 0; y < rh; y++) {
    const size_t start = (size_t)(ry + y) * width + rx;
    const int in_rows = down && ry + y >= fy0 && ry + y < fy0 + down * 8;
    if (!blend) {
      /* Written as it is: the canvas takes the row ('shown'), the row moves to its packed place. */
      if (!plan->previous) memcpy(ref + start, cur + start, (size_t)rw * 4);
      memmove(out + k, cur + start, (size_t)rw * 4);
      k += rw;
      continue;
    }
    int x = 0;
#ifdef __wasm_simd128__
    if (plan->lossless) {
      /* A lossless blend only passes when every non-opaque pixel equals the canvas, so the rectangle holds 0 or opaque
       * pixels and the canvas becomes the frame either way. Each store lands at or before what was already loaded. */
      for (; x + 4 <= rw; x += 4, k += 4) {
        const v128_t q = wasm_v128_load(cur + start + x), r = wasm_v128_load(ref + start + x);
        if (!plan->previous) wasm_v128_store(ref + start + x, q);
        wasm_v128_store(out + k, wasm_v128_andnot(q, wasm_i32x4_eq(q, r)));
      }
    }
#endif
    for (; x < rw; x++, k++) {
      const size_t i = start + x;
      const uint32_t q = cur[i];
      uint32_t s = q;
      if (blend && plan->lossless) {
        /* IncreaseTransparency: what the canvas already shows becomes see-through. */
        if (ref[i] == q) s = 0;
      } else if (blend) {
        const int ax = rx + x;
        const uint32_t block = in_rows && ax >= fx0 && ax < fx0 + across * 8 ? plan->blocks[((ry + y - fy0) >> 3) * across + ((ax - fx0) >> 3)] : KW_NOT_FLAT;
        if (block != KW_NOT_FLAT) s = block;
        else if (plan->alpha_safe && (q >> 24) != 0 && (q >> 24) != 255) s = q & 0x00ffffffu;
      }
      if (!plan->previous) {
        /* Under lossless coding a written pixel shows the new original; a transparent one keeps the canvas. */
        if (!blend || s >> 24 == 255) ref[i] = q;
        else if (s >> 24) ref[i] = blend_pixel(s, ref[i]);
      }
      out[k] = s;
    }
  }
  if (plan->previous) {
    /* libwebp's bookkeeping: the canvas becomes the frame; the old canvas holds the rectangle until the next frame. */
    plan->reference = cur; plan->input = ref;
  }
  plan->output = out;
  plan->skip = 0; plan->x = rx; plan->y = ry; plan->width = rw; plan->height = rh; plan->blend = blend; plan->dispose = dispose;
  plan->index = plan->count++;
  plan->has_previous = 1; plan->px = rx; plan->py = ry; plan->pw = rw; plan->ph = rh;
  return 1;
}

/* ---- Resampling -----------------------------------------------------------------------------------------------------
 * kw_resize filters premultiplied colour, so RGB hidden under alpha 0 never reaches a visible pixel, and it does so in
 * integers, so every machine writes the same bytes. The weights of an output pixel are KW_UNIT-bit integers that sum to
 * exactly 1 << KW_UNIT; the first pass keeps every bit in int32, the second in int64, and the only rounding is the
 * final colour / alpha division. A shape of one colour therefore keeps exactly that colour whatever its alpha does.
 * Only the weight tables use floating point (IEEE doubles and the sin compiled into this module: no host maths). */
#define KW_UNIT 14
#define KW_MOST_POSITIVE 33025  /* a row's positive weights x 255 x 255 must still fit an int32 */
typedef struct { int taps, *start, *count; int32_t *weights; } Axis;
static void axis_free(Axis *axis) { free(axis->start); free(axis->count); free(axis->weights); }
static double lanczos3(double x) {
  if (x == 0) return 1;
  if (x <= -3 || x >= 3) return 0;
  const double at = 3.14159265358979323846 * x;
  return 3 * sin(at) * sin(at / 3) / (at * at);
}
/* The taps of every output position along one axis: source positions [start, start + count) and their weights.
 * filter 0 weighs each source pixel by how much of the output pixel's footprint it covers (exact integer overlaps);
 * filter 1 is Lanczos3, stretched by the shrink ratio so that it also low-passes. Taps beyond the picture fold onto
 * its edge pixel. */
static int axis_init(Axis *axis, int from, int to, int filter) {
  const double ratio = (double)from / to, stretch = ratio > 1 ? ratio : 1, reach = 3 * stretch;
  const int64_t most = filter ? (int64_t)(2 * reach) + 2 : from / to + 2;
  axis->taps = most < from ? (int)most : from;
  axis->start = alloc_array(to, sizeof(int));
  axis->count = alloc_array(to, sizeof(int));
  axis->weights = alloc_array((uint64_t)to * axis->taps, sizeof(int32_t));
  double *raw = alloc_array(axis->taps, sizeof(double));
  int ok = axis->start && axis->count && axis->weights && raw;
  for (int x = 0; ok && x < to; x++) {
    int first, last;
    if (filter) {
      /* Centre of output pixel x in source pixel coordinates, from one correctly rounded division. */
      const double centre = ((2.0 * x + 1) * from - to) / (2.0 * to);
      const int low = (int)floor(centre - reach) + 1, high = (int)ceil(centre + reach) - 1;
      first = low < 0 ? 0 : low; last = high > from - 1 ? from - 1 : high;
      for (int i = 0; i <= last - first; i++) raw[i] = 0;
      for (int i = low; i <= high; i++) raw[(i < first ? first : i > last ? last : i) - first] += lanczos3((i - centre) / stretch);
    } else {
      /* On a grid of from x to steps, source pixel i covers [i * to, (i + 1) * to) and output pixel x [x * from, (x + 1) * from). */
      const int64_t begin = (int64_t)x * from, end = begin + from;
      first = (int)(begin / to); last = (int)((end - 1) / to);
      for (int i = first; i <= last; i++) {
        const int64_t a = (int64_t)i * to, b = a + to;
        raw[i - first] = (double)((b < end ? b : end) - (a > begin ? a : begin));
      }
    }
    const int count = last - first + 1;
    int32_t *weights = axis->weights + (size_t)x * axis->taps, edge = 0, positive = 0;
    double total = 0, running = 0;
    for (int i = 0; i < count; i++) total += raw[i];
    ok = total > 0;
    for (int i = 0; ok && i < count; i++) {
      /* Rounding the running sum, not each weight: the last one lands on 1 << KW_UNIT, so the weights sum to it. */
      running += raw[i];
      const int32_t next = (int32_t)floor(running / total * (1 << KW_UNIT) + 0.5);
      weights[i] = next - edge; edge = next;
      if (weights[i] > 0) positive += weights[i];
    }
    ok = ok && positive <= KW_MOST_POSITIVE;
    axis->start[x] = first; axis->count[x] = count;
  }
  free(raw);
  return ok;
}
/* One source row as premultiplied (r*a, g*a, b*a, a) in `source`, then filtered to the output width in `out`. */
static void resample_row(const uint8_t *rgba, int width, const Axis *axis, int to, int32_t *source, int32_t *out) {
  for (int x = 0; x < width; x++, rgba += 4) {
    const int32_t alpha = rgba[3];
    source[x * 4] = rgba[0] * alpha; source[x * 4 + 1] = rgba[1] * alpha; source[x * 4 + 2] = rgba[2] * alpha; source[x * 4 + 3] = alpha;
  }
  for (int x = 0; x < to; x++, out += 4) {
    const int32_t *weights = axis->weights + (size_t)x * axis->taps, *pixel = source + (size_t)axis->start[x] * 4;
    int32_t r = 0, g = 0, b = 0, a = 0;
    for (int i = 0; i < axis->count[x]; i++, pixel += 4) {
      const int32_t weight = weights[i];
      r += weight * pixel[0]; g += weight * pixel[1]; b += weight * pixel[2]; a += weight * pixel[3];
    }
    out[0] = r; out[1] = g; out[2] = b; out[3] = a;
  }
}
/* Straight-alpha RGBA resampled to to_width x to_height in the result buffer; filter 0 box (area average, for
 * shrinking), 1 Lanczos3. Pixels whose alpha rounds to 0 come out as 0,0,0,0. The same size is a plain copy. */
int kw_resize(const uint8_t *rgba, int width, int height, int to_width, int to_height, int filter) {
  clear_result();
  if (!rgba || width < 1 || height < 1 || to_width < 1 || to_height < 1 || filter < 0 || filter > 1) return 0;
  if ((uint64_t)width * height > KW_MOST_BYTES / 4 || (uint64_t)to_width * to_height > KW_MOST_BYTES / 4) return 0;
  const size_t row = (size_t)to_width * 4;
  uint8_t *out = malloc(row * to_height);
  if (!out) return 0;
  if (width == to_width && height == to_height) {
    memcpy(out, rgba, row * to_height);
    result = out; result_size = row * to_height;
    return 1;
  }
  Axis across = { 0 }, down = { 0 };
  int ok = axis_init(&across, width, to_width, filter) && axis_init(&down, height, to_height, filter);
  /* Only the filtered rows the vertical taps can still reach are kept: a ring of down.taps rows. */
  int32_t *ring = ok ? alloc_array((uint64_t)down.taps * row, sizeof(int32_t)) : NULL, *source = ok ? alloc_array((uint64_t)width * 4, sizeof(int32_t)) : NULL;
  int64_t *sums = ok ? alloc_array(row, sizeof(int64_t)) : NULL;
  ok = ring && source && sums;
  int ready = 0;  /* source rows below this one are filtered (or were never needed) */
  for (int y = 0; ok && y < to_height; y++) {
    const int first = down.start[y], count = down.count[y];
    const int32_t *weights = down.weights + (size_t)y * down.taps;
    if (ready < first) ready = first;
    for (; ready < first + count; ready++)
      resample_row(rgba + (size_t)ready * width * 4, width, &across, to_width, source, ring + (size_t)(ready % down.taps) * row);
    memset(sums, 0, sizeof(int64_t) * row);
    for (int i = 0; i < count; i++) {
      const int32_t *line = ring + (size_t)((first + i) % down.taps) * row;
      const int64_t weight = weights[i];
      if (weight) for (size_t x = 0; x < row; x++) sums[x] += weight * line[x];
    }
    uint8_t *pixel = out + (size_t)y * row;
    for (size_t x = 0; x < row; x += 4, pixel += 4) {
      /* Colour is divided by the unclamped alpha sum; clamping it first would tint the edges Lanczos overshoots. */
      const int64_t alpha = sums[x + 3];
      const int64_t opacity = alpha <= 0 ? 0 : (alpha + ((int64_t)1 << (2 * KW_UNIT - 1))) >> (2 * KW_UNIT);
      if (!opacity) { pixel[0] = pixel[1] = pixel[2] = pixel[3] = 0; continue; }
      for (int c = 0; c < 3; c++) {
        const int64_t value = sums[x + c] <= 0 ? 0 : (2 * sums[x + c] + alpha) / (2 * alpha);
        pixel[c] = value > 255 ? 255 : (uint8_t)value;
      }
      pixel[3] = opacity > 255 ? 255 : (uint8_t)opacity;
    }
  }
  axis_free(&across); axis_free(&down);
  free(ring); free(source); free(sums);
  if (!ok) { free(out); return 0; }
  result = out; result_size = row * to_height;
  return 1;
}

/* ---- WebP decoding -------------------------------------------------------------------------------------------------- */
WebPAnimDecoder *kw_decoder_new(const uint8_t *data, size_t size) {
  WebPAnimDecoderOptions options;
  if (!WebPAnimDecoderOptionsInit(&options)) return NULL;
  options.color_mode = MODE_RGBA;
  WebPData input = { data, size };
  return WebPAnimDecoderNew(&input, &options);
}
int kw_decoder_info(WebPAnimDecoder *decoder, uint32_t *output) {
  WebPAnimInfo info;
  if (!decoder || !WebPAnimDecoderGetInfo(decoder, &info)) return 0;
  output[0] = info.canvas_width; output[1] = info.canvas_height;
  output[2] = info.loop_count; output[3] = info.frame_count;
  return 1;
}
uint8_t *kw_decoder_next(WebPAnimDecoder *decoder, int *timestamp) {
  uint8_t *rgba = NULL;
  if (!decoder || !WebPAnimDecoderGetNext(decoder, &rgba, timestamp)) return NULL;
  return rgba;
}
void kw_decoder_delete(WebPAnimDecoder *decoder) { WebPAnimDecoderDelete(decoder); }
