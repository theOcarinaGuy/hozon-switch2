/* gfx — EGL/GLES3 renderer for the Hozon UI. See gfx.h. */
#include "gfx.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <switch.h>

#include <EGL/egl.h>
#include <GLES3/gl3.h>

#define STB_TRUETYPE_IMPLEMENTATION
#include "stb_truetype.h"
#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

#include "font_bold_ttf.h"
#include "font_regular_ttf.h"
#include "logo_jpg.h"
#include "notosansjp_ttf.h"


/* ------------------------------------------------------ CJK glyphs (on demand)
 *
 * A full Japanese atlas does not fit, so glyphs are rasterized the first time
 * they are drawn and packed into a shared page. ASCII still comes from Mulish;
 * everything above U+007F comes from Noto Sans JP. */

#define CJK_ATLAS 2048
#define CJK_MAX_GLYPHS 1024

typedef struct {
    int cp;
    float advance;
    float x, y, w, h;
    float u0, v0, u1, v1;
} CjkGlyph;

static struct {
    stbtt_fontinfo info;
    int ready;
    unsigned char *atlas;
    GLuint tex;
    int pen_x, pen_y, row_h;
    CjkGlyph g[CJK_MAX_GLYPHS];
    int ng;
    float scale;
} s_cjk;

static void cjk_init(void)
{
    if (!stbtt_InitFont(&s_cjk.info, notosansjp_ttf,
                        stbtt_GetFontOffsetForIndex(notosansjp_ttf, 0)))
        return;
    s_cjk.scale = stbtt_ScaleForPixelHeight(&s_cjk.info, 24);
    s_cjk.atlas = calloc(1, (size_t)CJK_ATLAS * CJK_ATLAS * 4);
    if (!s_cjk.atlas) return;
    s_cjk.tex = gfx_texture_rgba(s_cjk.atlas, CJK_ATLAS, CJK_ATLAS);
    s_cjk.pen_x = s_cjk.pen_y = s_cjk.row_h = 0;
    s_cjk.ng = 0;
    s_cjk.ready = 1;
}

static CjkGlyph *cjk_glyph(int cp)
{
    if (!s_cjk.ready) return NULL;
    for (int i = 0; i < s_cjk.ng; i++)
        if (s_cjk.g[i].cp == cp) return &s_cjk.g[i];
    if (s_cjk.ng >= CJK_MAX_GLYPHS) return NULL;

    int adv = 0, lsb = 0;
    stbtt_GetCodepointHMetrics(&s_cjk.info, cp, &adv, &lsb);
    int ix0, iy0, ix1, iy1;
    stbtt_GetCodepointBitmapBox(&s_cjk.info, cp, s_cjk.scale, s_cjk.scale, &ix0, &iy0, &ix1, &iy1);
    int w = ix1 - ix0, h = iy1 - iy0;

    CjkGlyph *g = &s_cjk.g[s_cjk.ng];
    memset(g, 0, sizeof *g);
    g->cp = cp;
    g->advance = adv * s_cjk.scale;
    g->x = (float)ix0;
    g->y = (float)iy0;
    if (w <= 0 || h <= 0) {
        s_cjk.ng++;
        return g;
    }
    if (s_cjk.pen_x + w + 1 > CJK_ATLAS) {
        s_cjk.pen_y += s_cjk.row_h + 1;
        s_cjk.pen_x = 0;
        s_cjk.row_h = 0;
    }
    if (s_cjk.pen_y + h + 1 > CJK_ATLAS) return NULL;

    unsigned char *bmp = malloc((size_t)w * h);
    unsigned char *rgba = malloc((size_t)w * h * 4);
    if (!bmp || !rgba) {
        free(bmp);
        free(rgba);
        return NULL;
    }
    stbtt_MakeCodepointBitmap(&s_cjk.info, bmp, w, h, w, s_cjk.scale, s_cjk.scale, cp);
    for (int i = 0; i < w * h; i++) {
        rgba[i * 4 + 0] = 255;
        rgba[i * 4 + 1] = 255;
        rgba[i * 4 + 2] = 255;
        rgba[i * 4 + 3] = bmp[i];
    }
    for (int yy = 0; yy < h; yy++)
        memcpy(s_cjk.atlas + ((size_t)(s_cjk.pen_y + yy) * CJK_ATLAS + s_cjk.pen_x) * 4,
               rgba + (size_t)yy * w * 4, (size_t)w * 4);
    glBindTexture(GL_TEXTURE_2D, s_cjk.tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexSubImage2D(GL_TEXTURE_2D, 0, s_cjk.pen_x, s_cjk.pen_y, w, h, GL_RGBA, GL_UNSIGNED_BYTE,
                    rgba);
    free(bmp);
    free(rgba);

    g->w = (float)w;
    g->h = (float)h;
    g->u0 = (float)s_cjk.pen_x / CJK_ATLAS;
    g->v0 = (float)s_cjk.pen_y / CJK_ATLAS;
    g->u1 = (float)(s_cjk.pen_x + w) / CJK_ATLAS;
    g->v1 = (float)(s_cjk.pen_y + h) / CJK_ATLAS;
    s_cjk.pen_x += w + 1;
    if (h > s_cjk.row_h) s_cjk.row_h = h;
    s_cjk.ng++;
    return g;
}

static int utf8_next(const char **pp)
{
    const unsigned char *p = (const unsigned char *)*pp;
    int cp = *p++;
    int extra = 0;
    if (cp >= 0xF0) { cp &= 0x07; extra = 3; }
    else if (cp >= 0xE0) { cp &= 0x0F; extra = 2; }
    else if (cp >= 0xC0) { cp &= 0x1F; extra = 1; }
    for (int i = 0; i < extra; i++)
        if ((*p & 0xC0) == 0x80) cp = (cp << 6) | (*p++ & 0x3F);
    *pp = (const char *)p;
    return cp;
}

#define ATLAS_W 512
#define ATLAS_H 512
#define FIRST_CP 32
#define NUM_CP 96
#define MAX_VERTS (1 << 16)

typedef struct {
    float x, y, u, v;
    uint32_t col;
} Vertex;

typedef struct {
    stbtt_packedchar chars[NUM_CP];
    GLuint tex;
    float size;
    float ascent;
} Font;

static EGLDisplay s_display;
static EGLContext s_context;
static EGLSurface s_surface;
static int s_w, s_h;

static GLuint s_program, s_vbo, s_vao;
static GLint s_u_res, s_u_tex;
static Vertex *s_verts;
static int s_nverts;
static GLuint s_tex_bound;
static GLuint s_white;
static GfxTex s_logo;
static char s_shot_path[256];

static Font s_fonts[F_COUNT];

static const char *const VS =
    "#version 300 es\n"
    "layout(location=0) in vec2 a_pos;\n"
    "layout(location=1) in vec2 a_uv;\n"
    "layout(location=2) in vec4 a_col;\n"
    "uniform vec2 u_res;\n"
    "out vec2 v_uv; out vec4 v_col;\n"
    "void main(){\n"
    "  v_uv = a_uv; v_col = a_col;\n"
    "  gl_Position = vec4(a_pos.x / u_res.x * 2.0 - 1.0, 1.0 - a_pos.y / u_res.y * 2.0, 0.0, 1.0);\n"
    "}\n";

static const char *const FS =
    "#version 300 es\n"
    "precision mediump float;\n"
    "in vec2 v_uv; in vec4 v_col; out vec4 o;\n"
    "uniform sampler2D u_tex;\n"
    "void main(){ o = v_col * texture(u_tex, v_uv); }\n";

/* The vertex colour is read as four bytes in memory order, so an 0xRRGGBBAA
 * literal has to be packed as ABGR before it reaches the buffer. */
static uint32_t pack_rgba(uint32_t rgba)
{
    uint32_t r = (rgba >> 24) & 0xffu, g = (rgba >> 16) & 0xffu;
    uint32_t b = (rgba >> 8) & 0xffu, a = rgba & 0xffu;
    return r | (g << 8) | (b << 16) | (a << 24);
}

static GLuint compile(GLenum type, const char *src)
{
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    GLint ok;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetShaderInfoLog(s, sizeof log, NULL, log);
        printf("gfx: shader: %s\n", log);
        return 0;
    }
    return s;
}

static int create_window(void)
{
    s_display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (!eglInitialize(s_display, NULL, NULL)) {
        printf("gfx: eglInitialize 0x%x\n", eglGetError());
        return -1;
    }
    eglBindAPI(EGL_OPENGL_ES_API);
    const EGLint cfg_attr[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
                               EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
                               EGL_ALPHA_SIZE, 8, EGL_NONE};
    EGLConfig cfg;
    EGLint n;
    if (!eglChooseConfig(s_display, cfg_attr, &cfg, 1, &n) || n == 0) {
        printf("gfx: eglChooseConfig 0x%x\n", eglGetError());
        return -1;
    }
    s_surface = eglCreateWindowSurface(s_display, cfg, nwindowGetDefault(), NULL);
    if (s_surface == EGL_NO_SURFACE) {
        printf("gfx: eglCreateWindowSurface 0x%x\n", eglGetError());
        return -1;
    }
    const EGLint ctx_attr[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_NONE};
    s_context = eglCreateContext(s_display, cfg, EGL_NO_CONTEXT, ctx_attr);
    if (s_context == EGL_NO_CONTEXT) {
        printf("gfx: eglCreateContext 0x%x\n", eglGetError());
        return -1;
    }
    eglMakeCurrent(s_display, s_surface, s_surface, s_context);
    eglQuerySurface(s_display, s_surface, EGL_WIDTH, &s_w);
    eglQuerySurface(s_display, s_surface, EGL_HEIGHT, &s_h);
    return 0;
}

static Font *font_init(Font *f, const uint8_t *ttf, float pixel_size)
{
    unsigned char *atlas = malloc(ATLAS_W * ATLAS_H);
    stbtt_pack_context pc;
    stbtt_PackBegin(&pc, atlas, ATLAS_W, ATLAS_H, 0, 1, NULL);
    stbtt_PackSetOversampling(&pc, 2, 2);
    stbtt_PackFontRange(&pc, ttf, 0, pixel_size, FIRST_CP, NUM_CP, f->chars);
    stbtt_PackEnd(&pc);

    unsigned char *rgba = malloc(ATLAS_W * ATLAS_H * 4);
    for (int i = 0; i < ATLAS_W * ATLAS_H; i++) {
        rgba[i * 4 + 0] = 255;
        rgba[i * 4 + 1] = 255;
        rgba[i * 4 + 2] = 255;
        rgba[i * 4 + 3] = atlas[i];
    }
    f->tex = gfx_texture_rgba(rgba, ATLAS_W, ATLAS_H);
    f->size = pixel_size;
    stbtt_fontinfo info;
    if (stbtt_InitFont(&info, ttf, stbtt_GetFontOffsetForIndex(ttf, 0))) {
        int asc = 0, desc = 0, gap = 0;
        stbtt_GetFontVMetrics(&info, &asc, &desc, &gap);
        f->ascent = asc * stbtt_ScaleForPixelHeight(&info, pixel_size);
    }
    free(rgba);
    free(atlas);
    return f;
}

int gfx_init(void)
{
    if (create_window() != 0) return -1;
    printf("gfx: %dx%d  %s\n", s_w, s_h, glGetString(GL_RENDERER));

    s_program = glCreateProgram();
    GLuint vs = compile(GL_VERTEX_SHADER, VS);
    GLuint fs = compile(GL_FRAGMENT_SHADER, FS);
    if (!vs || !fs) return -1;
    glAttachShader(s_program, vs);
    glAttachShader(s_program, fs);
    glLinkProgram(s_program);
    s_u_res = glGetUniformLocation(s_program, "u_res");
    s_u_tex = glGetUniformLocation(s_program, "u_tex");

    glGenVertexArrays(1, &s_vao);
    glBindVertexArray(s_vao);
    glGenBuffers(1, &s_vbo);
    glBindBuffer(GL_ARRAY_BUFFER, s_vbo);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)MAX_VERTS * sizeof(Vertex), NULL, GL_DYNAMIC_DRAW);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(Vertex), (void *)0);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(Vertex), (void *)(2 * sizeof(float)));
    glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(Vertex), (void *)(4 * sizeof(float)));
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glEnableVertexAttribArray(2);
    s_verts = malloc((size_t)MAX_VERTS * sizeof(Vertex));
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

    uint8_t white[4] = {255, 255, 255, 255};
    s_white = gfx_texture_rgba(white, 1, 1);
    s_tex_bound = s_white;

    font_init(&s_fonts[F_REG18], font_regular_ttf, 18);
    font_init(&s_fonts[F_REG24], font_regular_ttf, 24);
    font_init(&s_fonts[F_BOLD24], font_bold_ttf, 24);
    font_init(&s_fonts[F_BOLD40], font_bold_ttf, 40);
    cjk_init();

    int lw = 0, lh = 0;
    s_logo = gfx_texture_jpeg(logo_jpg, logo_jpg_size, &lw, &lh);
    if (!s_logo) printf("gfx: logo decode failed: %s\n", stbi_failure_reason());
    return 0;
}

void gfx_shutdown(void)
{
    eglMakeCurrent(s_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglDestroyContext(s_display, s_context);
    eglDestroySurface(s_display, s_surface);
    eglTerminate(s_display);
}

int gfx_width(void) { return s_w; }
int gfx_height(void) { return s_h; }

static void flush(void)
{
    if (!s_nverts) return;
    glUseProgram(s_program);
    glUniform2f(s_u_res, (float)s_w, (float)s_h);
    glUniform1i(s_u_tex, 0);
    glBindTexture(GL_TEXTURE_2D, s_tex_bound);
    glBindBuffer(GL_ARRAY_BUFFER, s_vbo);
    glBufferSubData(GL_ARRAY_BUFFER, 0, (GLsizeiptr)s_nverts * sizeof(Vertex), s_verts);
    glDrawArrays(GL_TRIANGLES, 0, s_nverts);
    s_nverts = 0;
}

static void bind_tex(GLuint tex)
{
    if (tex == s_tex_bound) return;
    flush();
    s_tex_bound = tex;
}

static void quad(float x, float y, float w, float h, float u0, float v0, float u1, float v1,
                 uint32_t rgba)
{
    if (s_nverts + 6 > MAX_VERTS) flush();
    uint32_t col = pack_rgba(rgba);
    Vertex *v = &s_verts[s_nverts];
    v[0] = (Vertex){x, y, u0, v0, col};
    v[1] = (Vertex){x + w, y, u1, v0, col};
    v[2] = (Vertex){x + w, y + h, u1, v1, col};
    v[3] = (Vertex){x, y, u0, v0, col};
    v[4] = (Vertex){x + w, y + h, u1, v1, col};
    v[5] = (Vertex){x, y + h, u0, v1, col};
    s_nverts += 6;
}

void gfx_begin(void)
{
    glViewport(0, 0, s_w, s_h);
    glClearColor(0.059f, 0.067f, 0.082f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
}

void gfx_end(void)
{
    flush();
    if (s_shot_path[0]) {
        unsigned char *px = malloc((size_t)s_w * s_h * 4);
        if (px) {
            glPixelStorei(GL_PACK_ALIGNMENT, 1);
            glReadPixels(0, 0, s_w, s_h, GL_RGBA, GL_UNSIGNED_BYTE, px);
            for (int y = 0; y < s_h / 2; y++) { /* GL is bottom-up */
                unsigned char *a = px + (size_t)y * s_w * 4;
                unsigned char *b = px + (size_t)(s_h - 1 - y) * s_w * 4;
                for (int x = 0; x < s_w * 4; x++) {
                    unsigned char t = a[x];
                    a[x] = b[x];
                    b[x] = t;
                }
            }
            stbi_write_png(s_shot_path, s_w, s_h, 4, px, s_w * 4);
            free(px);
        }
        s_shot_path[0] = 0;
    }
    eglSwapBuffers(s_display, s_surface);
}

void gfx_rect(float x, float y, float w, float h, uint32_t rgba)
{
    bind_tex(s_white);
    quad(x, y, w, h, 0, 0, 1, 1, rgba);
}

void gfx_border(float x, float y, float w, float h, float t, uint32_t rgba)
{
    gfx_rect(x, y, w, t, rgba);
    gfx_rect(x, y + h - t, w, t, rgba);
    gfx_rect(x, y, t, h, rgba);
    gfx_rect(x + w - t, y, t, h, rgba);
}

void gfx_text(GfxFont f, float x, float y, const char *s, uint32_t rgba)
{
    Font *ft = &s_fonts[f];
    float baseline = y + ft->ascent;
    while (*s) {
        int cp = utf8_next(&s);
        if (cp < 0x80) {
            if (cp < FIRST_CP || cp >= FIRST_CP + NUM_CP) continue;
            bind_tex(ft->tex);
            stbtt_aligned_quad q;
            float xpos = x, ypos = baseline;
            stbtt_GetPackedQuad(ft->chars, ATLAS_W, ATLAS_H, cp - FIRST_CP, &xpos, &ypos, &q, 1);
            quad(q.x0, q.y0, q.x1 - q.x0, q.y1 - q.y0, q.s0, q.t0, q.s1, q.t1, rgba);
            x = xpos;
        } else {
            CjkGlyph *g = cjk_glyph(cp);
            if (!g) continue;
            if (g->w > 0 && g->h > 0) {
                bind_tex(s_cjk.tex);
                quad(x + g->x, baseline + g->y, g->w, g->h, g->u0, g->v0, g->u1, g->v1, rgba);
            }
            x += g->advance;
        }
    }
}

float gfx_text_width(GfxFont f, const char *s)
{
    float x = 0;
    while (*s) {
        int cp = utf8_next(&s);
        if (cp < 0x80) {
            if (cp < FIRST_CP || cp >= FIRST_CP + NUM_CP) continue;
            x += s_fonts[f].chars[cp - FIRST_CP].xadvance;
        } else {
            CjkGlyph *g = cjk_glyph(cp);
            if (g) x += g->advance;
        }
    }
    return x;
}

void gfx_image(GfxTex t, float x, float y, float w, float h, uint32_t tint)
{
    bind_tex(t ? t : s_white);
    quad(x, y, w, h, 0, 0, 1, 1, tint);
}

GfxTex gfx_texture_rgba(const uint8_t *rgba, int w, int h)
{
    GLuint t;
    glGenTextures(1, &t);
    glBindTexture(GL_TEXTURE_2D, t);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    s_tex_bound = t;
    return t;
}

GfxTex gfx_texture_jpeg(const uint8_t *data, size_t len, int *out_w, int *out_h)
{
    int w = 0, h = 0, comp = 0;
    unsigned char *px = stbi_load_from_memory(data, (int)len, &w, &h, &comp, 4);
    if (!px) return 0;
    GfxTex t = gfx_texture_rgba(px, w, h);
    stbi_image_free(px);
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
    return t;
}

void gfx_request_screenshot(const char *path)
{
    snprintf(s_shot_path, sizeof s_shot_path, "%s", path);
}



GfxTex gfx_logo(void) { return s_logo; }
