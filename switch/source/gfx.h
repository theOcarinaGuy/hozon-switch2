/* gfx — EGL/GLES3 renderer for the Hozon UI.
 *
 * Batched 2D drawing: solid rects, textured images and text from embedded
 * Mulish atlases. Everything goes through one shader and one dynamic buffer;
 * the batch is flushed whenever the texture changes and at frame end.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

typedef enum {
    F_REG18,  /* body, dim labels */
    F_REG24,  /* list rows */
    F_BOLD24, /* card titles */
    F_BOLD40, /* app title */
    F_COUNT
} GfxFont;

typedef uint32_t GfxTex;

/* 0 on success; a nonzero value means "no GL", and the caller should fall back
 * to the text console UI. */
int gfx_init(void);
void gfx_shutdown(void);

int gfx_width(void);
int gfx_height(void);

void gfx_begin(void);
void gfx_end(void);

void gfx_rect(float x, float y, float w, float h, uint32_t rgba);
void gfx_border(float x, float y, float w, float h, float t, uint32_t rgba);
void gfx_text(GfxFont f, float x, float y, const char *s, uint32_t rgba);
float gfx_text_width(GfxFont f, const char *s);
void gfx_image(GfxTex t, float x, float y, float w, float h, uint32_t tint);

GfxTex gfx_texture_rgba(const uint8_t *rgba, int w, int h);
GfxTex gfx_texture_jpeg(const uint8_t *data, size_t len, int *out_w, int *out_h);

/* The app's own icon, decoded once at init. */
GfxTex gfx_logo(void);

/* Ask for one PNG of the next finished frame, written to path. */
void gfx_request_screenshot(const char *path);
