/* Engine renderer (render.h).

   The camera matrix folds the perspective and the 640x480 viewport into one
   4x4 so a single SH4ZAM FTRV per vertex yields (x*w, y*w, -, w). Vertices
   in front of the near plane are divided with FSRRA and written straight to
   the Tile Accelerator through the store queues (pvr_dr). Triangles that
   cross the near plane are clipped in that homogeneous space, which keeps
   UVs, colours and depth linear.

   The per-vertex loops (transform, outcodes, projection, store-queue
   writes, triangle tests) are SH-4 assembly in xform.S; this file keeps
   the decisions around them and the rare paths (near-plane clipping).
   Build with ENG_XF_CHECK to run the C each routine replaces beside it and
   count any difference in xf_checked/xf_mismatch.

   engine_assets.h (the game's) supplies the texture table: ENG_TEX_COUNT
   entries ENG_TEX_ASSETS[i] (offset into ENG_TEX_PAK, bytes, w, h, fmt
   ENG_TEXFMT_RGB565/ENG_TEXFMT_ARGB4444, mip), ENG_TEX_MIP_BIAS(tex),
   optionally ENG_TEX_SETS/ENG_TEX_SET_COUNT (texture lists ended by -1
   that share a VRAM pool), and the PVR settings render_init applies. */
#include "render.h"
#include "prof.h"
#include "engine_assets.h"
#include <malloc.h>
#include <stdio.h>
#include <string.h>
#include <sh4zam/shz_sh4zam.h>

#define NEAR_W   R_NEAR_W
#define MAX_STRIP 512
#define MAX_MESH_VERTS 1024

extern const uint8_t ENG_TEX_PAK[];

RenderStats rstats;
Camera r_cam;
pvr_ptr_t r_textures[ENG_TEX_COUNT];

typedef struct { float x, y, w, u, v; uint32_t c, o; } CV;

static shz_mat4x4_t vp __attribute__((aligned(32)));
static float cam_f, cam_tx, cam_ty;
/* Horizontal pixels per unit of depth: cam_f, or less for an anamorphic
   picture (r_set_anamorphic). */
static float cam_fx, hsqueeze = 1.0f;
/* Viewport: full screen, or one half of a two-player split. Views are
   whole 32-pixel tile rows so the PVR's user tile clip trims them for free;
   every polygon header opts in to that clip. */
static float view_y0 = 0, view_y1 = 480, view_cx = 320, view_cy = 240;
static unsigned clip_mask = 16;
static const pvr_poly_hdr_t *cur_hdr, *sent_hdr;
static bool list_open;
/* Projected vertices and their clip outcodes, staged in the operand cache
   by eng_xf_stage (xform.S) for r_strip and r_mesh. */
static pvr_vertex_t stage_pv[MAX_MESH_VERTS] __attribute__((aligned(32)));
static uint8_t stage_code[MAX_MESH_VERTS];
/* A rigid mesh's projected positions {X/W, Y/W, 1/W, -}, from eng_xf_pos. */
static float stage_pos[MAX_MESH_VERTS][4] __attribute__((aligned(32)));

/* xform.S */
typedef struct { float near_w, xmax, y0, y1; uint8_t *codes; const uint32_t *col; } XfParams;
typedef struct { const pvr_vertex_t *pv; const uint8_t *codes; uint32_t clip_mask, sent, back; } MeshSubmit;
uint32_t eng_xf_stage(const RV *v, int n, pvr_vertex_t *out, const XfParams *p);
uint32_t eng_xf_stage_kv(const KV *v, int n, pvr_vertex_t *out, const XfParams *p);
void eng_sq_run(const pvr_vertex_t *src, int n);
void eng_xf_emit(const RV *v, int n);
int eng_sq_tris(MeshSubmit *ms, const uint16_t *idx, int ntri, int cull);
typedef struct { const float (*pos)[4]; const uint32_t *col; uint32_t sent, back; } StripSubmit;
uint32_t eng_xf_pos(const float (*pos)[4], int n, float (*out)[4], const XfParams *p);
void eng_sq_strips(StripSubmit *ss, const uint16_t *strips);
static XfParams xf = {NEAR_W, 640.0f, 0.0f, 480.0f, stage_code, NULL};

typedef struct { int key; pvr_poly_hdr_t hdr __attribute__((aligned(32))); } HeaderSlot;
#define MAX_HEADERS 160
static HeaderSlot *headers;
static int header_count;

/* ------------------------------------------------------------------ */
/* Setup                                                               */

/* Textures a set lists (ENG_TEX_SETS) share one VRAM pool, sized at boot
   for the biggest list, and are uploaded by render_load_tex_set; the rest
   stay resident from boot. The pool is a single block laid out afresh each
   time, so swapping sets never fragments VRAM. */
static uint8_t tex_pooled[ENG_TEX_COUNT];
static pvr_ptr_t tex_pool;
static size_t tex_pool_size;
#ifdef ENG_TEX_SETS
static int tex_set = -1;
static const int16_t *tex_list;   /* the list in the pool (sets can share one) */
#endif
#ifndef ENG_TEX_SET_NAME
#define ENG_TEX_SET_NAME "set"
#endif

static size_t tex_size(int tex) {
    return (ENG_TEX_ASSETS[tex].bytes + 31) & ~31u;
}

#ifdef ENG_TEX_SETS
static size_t set_tex_size(int id) {
    size_t n = 0;
    for(const int16_t *t = ENG_TEX_SETS[id]; *t >= 0; t++) n += tex_size(*t);
    return n;
}
#endif

static void load_textures(void) {
    size_t used = 0;
#ifdef ENG_TEX_SETS
    for(int id = 0; id < ENG_TEX_SET_COUNT; id++) {
        for(const int16_t *t = ENG_TEX_SETS[id]; *t >= 0; t++) tex_pooled[*t] = 1;
        size_t n = set_tex_size(id);
        if(n > tex_pool_size) tex_pool_size = n;
    }
#endif
    int resident = 0;
    for(int i = 0; i < ENG_TEX_COUNT; i++) {
        if(tex_pooled[i]) continue;
        size_t size = tex_size(i);
        r_textures[i] = pvr_mem_malloc(size);
        if(!r_textures[i]) {
            printf(ENG_NAME " render: VRAM exhausted at texture %d\n", i);
            continue;
        }
        pvr_txr_load(ENG_TEX_PAK + ENG_TEX_ASSETS[i].offset, r_textures[i], size);
        used += size;
        resident++;
    }
#ifdef ENG_TEX_SETS
    tex_pool = pvr_mem_malloc(tex_pool_size);
    if(!tex_pool) printf(ENG_NAME " render: no VRAM for the %lu KiB " ENG_TEX_SET_NAME " texture pool\n", (unsigned long)(tex_pool_size / 1024));
#endif
    printf(ENG_NAME " render: %d resident textures, %lu KiB VRAM; " ENG_TEX_SET_NAME " pool %lu KiB; %lu KiB free\n", resident,
           (unsigned long)(used / 1024), (unsigned long)(tex_pool_size / 1024), (unsigned long)(pvr_mem_available() / 1024));
}

void render_init(void) {
    pvr_init_params_t params = {
        /* OP, OP modifier (r_modvol), TR, TR modifier, PT. */
        .opb_sizes = ENG_OPB_SIZES,
        .vertex_buf_size = ENG_VTX_BUF_KIB * 1024,
        /* Measured: the CPU waits on the TA only ~0.1 ms a frame, so DMA
           to it is not worth having. */
        .dma_enabled = 0,
        .fsaa_enabled = 0,
        /* Presort: translucent polygons draw in submission order. The
           hardware autosort peels overlapping layers per tile and cost up to
           7 ms a frame on the console; callers submit back to front. */
        .autosort_disabled = 1,
        .opb_overflow_count = 3
    };
    if(pvr_init(&params) < 0) {
        printf(ENG_NAME " render: pvr_init failed\n");
        return;
    }
    pvr_set_bg_color(ENG_BG_COLOR);
    PVR_SET(PVR_PT_ALPHA_REF, ENG_PT_ALPHA_REF);
    /* FPU_CULL_VAL: the area under which PVR_CULLING_SMALL drops a
       triangle. KOS leaves it as the boot left it; this only has to catch
       the zero-area joins between strips, not real slivers. */
    union { float f; uint32_t u; } cull_val = {0.01f};
    PVR_SET(PVR_OBJECT_CLIP, cull_val.u);
    /* Inside a shadow volume, opaque and punch-through surfaces keep this
       much of their colour. */
    pvr_set_shadow_scale(true, ENG_SHADOW_SCALE);
    pvr_fog_table_color(ENG_FOG_COLOR);
    pvr_fog_table_linear(ENG_FOG_LINEAR);
    headers = memalign(32, sizeof(HeaderSlot) * MAX_HEADERS);
    load_textures();
}

void render_shutdown(void) {
    for(int i = 0; i < ENG_TEX_COUNT; i++)
        if(r_textures[i] && !tex_pooled[i]) pvr_mem_free(r_textures[i]);
    if(tex_pool) pvr_mem_free(tex_pool);
    free(headers);
    pvr_shutdown();
}

/* A header slot's key is ((tex + 1) << 10) | flags. */
static void compile_slot(HeaderSlot *s) {
    int tex = (s->key >> 10) - 1, flags = s->key & 0x3ff;
    pvr_list_t list = (flags & HF_LIST_MASK) == HF_PT ? PVR_LIST_PT_POLY :
                      (flags & HF_LIST_MASK) == HF_TR ? PVR_LIST_TR_POLY : PVR_LIST_OP_POLY;
    pvr_poly_cxt_t c;
    if(tex >= 0 && tex < ENG_TEX_COUNT && r_textures[tex]) {
        const ENG_TEX_ASSET_T *t = &ENG_TEX_ASSETS[tex];
        int fmt = (t->fmt == ENG_TEXFMT_ARGB4444 ? PVR_TXRFMT_ARGB4444 : PVR_TXRFMT_RGB565) |
                  PVR_TXRFMT_TWIDDLED;
        pvr_poly_cxt_txr(&c, list, fmt, t->w, t->h, r_textures[tex],
                         (flags & HF_POINT) ? PVR_FILTER_NEAREST : PVR_FILTER_BILINEAR);
        c.txr.mipmap = t->mip ? true : false;
        c.txr.mipmap_bias = ENG_TEX_MIP_BIAS(tex);
        c.txr.env = PVR_TXRENV_MODULATEALPHA;
        c.txr.uv_clamp = (flags & HF_CLAMP) ? PVR_UVCLAMP_UV : PVR_UVCLAMP_NONE;
    }
    else {
        pvr_poly_cxt_col(&c, list);
    }
    /* The vertices' offset colour, added after the texture. */
    if(flags & HF_SPEC) c.gen.specular = PVR_SPECULAR_ENABLE;
    /* Small, not none: strips are joined with zero-area triangles, which
       Flycast drops but the console rasterizes as dark streaks out to the
       tile edge (Tsudoken's lanterns and roof edges against the sky). It
       never culls by winding. */
    c.gen.culling = PVR_CULLING_SMALL;
    c.gen.clip_mode = PVR_USERCLIP_INSIDE;
    c.gen.fog_type = (flags & HF_NOFOG) ? PVR_FOG_DISABLE : PVR_FOG_TABLE;
    if(list == PVR_LIST_TR_POLY) {
        c.gen.alpha = true;
        c.blend.src = PVR_BLEND_SRCALPHA;
        c.blend.dst = (flags & HF_ADD) ? PVR_BLEND_ONE : PVR_BLEND_INVSRCALPHA;
        c.depth.write = PVR_DEPTHWRITE_DISABLE;
    }
    if(list == PVR_LIST_PT_POLY) c.gen.alpha = true;
    /* Opaque and punch-through surfaces take the shadow volumes (r_modvol),
       as the cheap shadow: no second colour, the vertices stay as they are. */
    if(list != PVR_LIST_TR_POLY) {
        c.fmt.modifier = true;
        c.gen.modifier_mode = false;
    }
    /* depth.write is the hardware's Z-write-disable bit despite its name
       (PVR_DEPTHWRITE_ENABLE is 0), so "false" here used to turn writes on:
       a translucent quad then hid anything translucent drawn after it and
       further away, even through its clear texels (one cloud cutting a
       straight edge through another). */
    if(flags & HF_NOZWRITE) c.depth.write = PVR_DEPTHWRITE_DISABLE;
    if(flags & HF_ZWRITE) c.depth.write = PVR_DEPTHWRITE_ENABLE;
    if(flags & HF_NOZTEST) c.depth.comparison = PVR_DEPTHCMP_ALWAYS;
    pvr_poly_compile(&s->hdr, &c);
}

const pvr_poly_hdr_t *r_header(int tex, int flags) {
    int key = ((tex + 1) << 10) | flags;
    for(int i = 0; i < header_count; i++)
        if(headers[i].key == key) return &headers[i].hdr;
    if(header_count >= MAX_HEADERS) {
        printf(ENG_NAME " render: header cache full\n");
        return &headers[0].hdr;
    }
    HeaderSlot *s = &headers[header_count++];
    s->key = key;
    compile_slot(s);
    return &s->hdr;
}

#ifdef ENG_TEX_SETS
void render_load_tex_set(int id) {
    if(!tex_pool) return;
    tex_set = id;
    if(ENG_TEX_SETS[id] == tex_list) return;
    /* The PVR may still be drawing the last frame from the pool. */
    pvr_wait_ready();
    pvr_wait_render_done();
    for(int i = 0; i < ENG_TEX_COUNT; i++)
        if(tex_pooled[i]) r_textures[i] = NULL;
    uint8_t *at = (uint8_t *)tex_pool;
    for(const int16_t *t = ENG_TEX_SETS[id]; *t >= 0; t++) {
        size_t size = tex_size(*t);
        r_textures[*t] = at;
        pvr_txr_load(ENG_TEX_PAK + ENG_TEX_ASSETS[*t].offset, at, size);
        at += size;
    }
    /* Headers are handed out once and kept, so the pool's are rebuilt in
       place: the new set's at their new addresses, the rest untextured. */
    for(int i = 0; i < header_count; i++) {
        int tex = (headers[i].key >> 10) - 1;
        if(tex >= 0 && tex_pooled[tex]) compile_slot(&headers[i]);
    }
    tex_list = ENG_TEX_SETS[id];
}
#else
void render_load_tex_set(int id) {
    (void)id;
}
#endif

/* The caller paces frames with pvr_wait_ready() before updating. */
void r_frame_begin(void) {
    pvr_scene_begin();
    rstats.tris = rstats.verts = 0;
}

#ifdef ENG_TA_SINK
/* Tile Accelerator back-pressure probe (ENG_TA_SINK): direct-render writes
   go to a cached scratch line instead of the store queues, so the CPU time
   of a frame without the TA can be set against the real one. Headers still
   go to the TA through pvr_prim; the frame shows no geometry. */
static uint8_t ta_sink[64] __attribute__((aligned(64)));
static uint32_t ta_saved_addr;
static bool ta_sunk;

static void ta_sink_begin(void) {
    if(!(ENG_TA_SINK) || ta_sunk) return;
    ta_saved_addr = pvr_dr_addr;
    pvr_dr_addr = (uint32_t)ta_sink;
    ta_sunk = true;
}

static void ta_sink_end(void) {
    if(!ta_sunk) return;
    pvr_dr_addr = ta_saved_addr;
    ta_sunk = false;
}
#else
static inline void ta_sink_begin(void) {}
static inline void ta_sink_end(void) {}
#endif

static pvr_list_t cur_list;

void r_list(pvr_list_t list) {
    cur_list = list;
    pvr_list_begin(list);
    ta_sink_begin();
    sent_hdr = NULL;
    cur_hdr = NULL;
    list_open = true;
    r_set_viewport(view_y0, view_y1);
}

void r_frame_end(void) {
    ta_sink_end();
    list_open = false;
    pvr_scene_finish();
}

/* ------------------------------------------------------------------ */
/* Matrices                                                            */

void m4_identity(float *m) {
    memset(m, 0, 16 * sizeof(float));
    m[0] = m[5] = m[10] = m[15] = 1.0f;
}

/* Saves and restores XMTRX (see render.h). */
void m4_mul(float *out, const float *a, const float *b) {
    shz_mat4x4_t saved;
    shz_xmtrx_store_4x4(&saved);
    shz_xmtrx_load_unaligned_4x4(a);
    shz_xmtrx_apply_unaligned_4x4(b);
    shz_xmtrx_store_unaligned_4x4(out);
    shz_xmtrx_load_4x4(&saved);
}

void m4_rot_z(float *m, float a) {
    /* Positive rolls the right side (+X) up. */
    float s = sinf(a), c = cosf(a);
    m4_identity(m);
    m[0] = c; m[1] = s;
    m[4] = -s; m[5] = c;
}

void m4_rot_axis(float *m, V3 n, float a) {
    float s = sinf(a), c = cosf(a), t = 1.0f - c;
    m4_identity(m);
    m[0] = t * n.x * n.x + c;       m[1] = t * n.x * n.y + s * n.z; m[2] = t * n.x * n.z - s * n.y;
    m[4] = t * n.x * n.y - s * n.z; m[5] = t * n.y * n.y + c;       m[6] = t * n.y * n.z + s * n.x;
    m[8] = t * n.x * n.z + s * n.y; m[9] = t * n.y * n.z - s * n.x; m[10] = t * n.z * n.z + c;
}

void m4_translate_rotate(float *m, V3 t, float yaw, float pitch, float roll) {
    /* Positive pitch raises the nose (+Z); SH4ZAM's positive X rotation lowers it. */
    shz_mat4x4_t saved;
    shz_xmtrx_store_4x4(&saved);
    shz_xmtrx_init_translation(t.x, t.y, t.z);
    shz_xmtrx_rotate_y(yaw);
    shz_xmtrx_rotate_x(-pitch);
    shz_xmtrx_rotate_z(roll);
    shz_xmtrx_store_unaligned_4x4(m);
    shz_xmtrx_load_4x4(&saved);
}

void m4_scale_apply(float *m, float sx, float sy, float sz) {
    for(int i = 0; i < 3; i++) {
        m[0 + i] *= sx;
        m[4 + i] *= sy;
        m[8 + i] *= sz;
    }
}

void r_set_viewport(float y0, float y1) {
    view_y0 = y0;
    view_y1 = y1;
    view_cy = (y0 + y1) * 0.5f;
    xf.y0 = y0;
    xf.y1 = y1;
    clip_mask = 16u;
    /* Tell the TA (only valid inside an open list). Never in the modifier
       list: a user clip after a volume there hangs the console (Flycast
       doesn't mind). r_modvol cuts each view's volumes to it instead. */
    if(list_open && cur_list != PVR_LIST_OP_MOD) {
        uint32_t *d = pvr_dr_target();
        d[0] = PVR_CMD_USERCLIP;
        d[1] = d[2] = d[3] = 0;
        d[4] = 0;                                 /* x min tile */
        d[5] = (uint32_t)(y0 / 32.0f);            /* y min tile */
        d[6] = 19;                                /* x max tile */
        d[7] = (uint32_t)((y1 - 1.0f) / 32.0f);   /* y max tile */
        pvr_dr_commit(d);
        sent_hdr = NULL;                          /* resend the header after it */
    }
}

/* Lengths of the clip-plane gradients in view space, for r_strip_bounded:
   left, right, top, bottom (set by r_set_camera). */
static float plane_g[4];

void r_set_camera(const Camera *c) {
    r_cam = *c;
    cam_f = 320.0f / tanf(c->fov * 0.5f);
    cam_fx = cam_f * hsqueeze;
    cam_tx = 320.0f / cam_fx;
    cam_ty = (view_y1 - view_y0) * 0.5f / cam_f;
    V3 r = c->right, u = c->up, f = c->fwd, e = c->pos;
    float re = vdot(r, e), ue = vdot(u, e), fe = vdot(f, e);
    float F = cam_f, FX = cam_fx, CX = view_cx, CY = view_cy;
    /* Rows of P*V, stored column-major. */
    float row[4][4] = {
        {FX * r.x + CX * f.x, FX * r.y + CX * f.y, FX * r.z + CX * f.z, -(FX * re + CX * fe)},
        {-F * u.x + CY * f.x, -F * u.y + CY * f.y, -F * u.z + CY * f.z, -(-F * ue + CY * fe)},
        {f.x, f.y, f.z, -fe},
        {f.x, f.y, f.z, -fe}
    };
    for(int col = 0; col < 4; col++)
        for(int rr = 0; rr < 4; rr++)
            vp.elem[col * 4 + rr] = row[rr][col];
    plane_g[0] = sqrtf(FX * FX + CX * CX);
    plane_g[1] = sqrtf(FX * FX + (640.0f - CX) * (640.0f - CX));
    plane_g[2] = sqrtf(F * F + (CY - view_y0) * (CY - view_y0));
    plane_g[3] = sqrtf(F * F + (view_y1 - CY) * (view_y1 - CY));
}

void r_load_vp(void) {
    shz_xmtrx_load_4x4(&vp);
}

void r_load_model(const float *m) {
    /* XMTRX = view-projection * model, multiplied by the FTRV unit. */
    shz_xmtrx_load_4x4(&vp);
    shz_xmtrx_apply_unaligned_4x4(m);
}

bool r_sphere_visible(V3 c, float radius) {
    V3 d = vsub(c, r_cam.pos);
    float z = vdot(d, r_cam.fwd);
    if(z + radius < NEAR_W) return false;
    float x = vdot(d, r_cam.right), y = vdot(d, r_cam.up);
    if(fabsf(x) > z * cam_tx + radius * 1.6f) return false;
    if(fabsf(y) > z * cam_ty + radius * 1.4f) return false;
    return true;
}

void r_set_anamorphic(float squeeze) {
    hsqueeze = squeeze;
}

void r_frustum_slopes(float *tx, float *ty) {
    *tx = cam_tx;
    *ty = cam_ty;
}

float r_view_depth(V3 p) {
    return vdot(vsub(p, r_cam.pos), r_cam.fwd);
}

bool r_project(V3 p, float *sx, float *sy, float *inv_w) {
    V3 d = vsub(p, r_cam.pos);
    float z = vdot(d, r_cam.fwd);
    if(z < NEAR_W) return false;
    float inv = 1.0f / z;
    *sx = view_cx + vdot(d, r_cam.right) * cam_fx * inv;
    *sy = view_cy - vdot(d, r_cam.up) * cam_f * inv;
    *inv_w = inv;
    return true;
}

/* ------------------------------------------------------------------ */
/* Submission                                                          */

#define MODVOL_MAX_PTS 32
#define MODVOL_MAX_TRIS 160   /* each input triangle fans to at most 5 */

/* A modifier-volume vertex on screen: x, y and 1/w. */
typedef struct { float x, y, z; } MV;

/* Clip a convex polygon on screen to s * (c - lim) <= 0, c its x (axis 0)
   or y (axis 1). 1/w is linear across the screen, so it interpolates
   exactly. */
static int clip_edge(const MV *in, int n, MV *out, int axis, float lim, float s) {
    int m = 0;
    for(int i = 0; i < n; i++) {
        const MV *p = &in[i], *q = &in[(i + 1) % n];
        float cp = axis ? p->y : p->x, cq = axis ? q->y : q->x;
        float dp = s * (cp - lim), dq = s * (cq - lim);
        if(dp <= 0) out[m++] = *p;
        if((dp < 0 && dq > 0) || (dp > 0 && dq < 0)) {
            float t = dp / (dp - dq);
            MV v = {p->x + (q->x - p->x) * t, p->y + (q->y - p->y) * t, p->z + (q->z - p->z) * t};
            if(axis) v.y = lim; else v.x = lim;
            out[m++] = v;
        }
    }
    return m;
}

static void send_mod_tri(const MV *a, const MV *b, const MV *c) {
    /* One triangle is 64 bytes: two store-queue bursts. */
    uint32_t *d = pvr_dr_target();
    float *f = (float *)d;
    d[0] = PVR_CMD_VERTEX_EOL;
    f[1] = a->x; f[2] = a->y; f[3] = a->z;
    f[4] = b->x; f[5] = b->y; f[6] = b->z;
    f[7] = c->x;
    pvr_dr_commit(d);
    d = pvr_dr_target();
    f = (float *)d;
    f[0] = c->y; f[1] = c->z;
    d[2] = d[3] = d[4] = d[5] = d[6] = d[7] = 0;
    pvr_dr_commit(d);
}

bool r_modvol(const V3 *pts, int np, const uint8_t (*tri)[3], int nt) {
    static pvr_mod_hdr_t open_hdr, close_hdr;
    static bool compiled;
    MV sp[MODVOL_MAX_PTS], out[MODVOL_MAX_TRIS][3];
    if(np > MODVOL_MAX_PTS || nt < 1 || nt > MODVOL_MAX_TRIS / 5) return false;
    for(int i = 0; i < np; i++)
        if(!r_project(pts[i], &sp[i].x, &sp[i].y, &sp[i].z)) return false;
    /* Each triangle is cut to the view's rectangle on screen: no user clip
       here (r_set_viewport) keeps a split screen's views apart, and a
       volume's far end close to the camera would otherwise project
       thousands of pixels off screen. Each cut is a plane through the eye:
       what it removes lies on rays the view never casts, and the cap it
       would need is edge-on, so the volume still counts right for every
       pixel of the view. */
    int n = 0;
    for(int t = 0; t < nt; t++) {
        const MV *a = &sp[tri[t][0]], *b = &sp[tri[t][1]], *c = &sp[tri[t][2]];
        /* Up to four cuts, each adding at most one vertex. */
        MV buf[2][7] = {{*a, *b, *c}};
        MV *p = buf[0], *q = buf[1];
        int m = 3;
        float lo = fminf(a->x, fminf(b->x, c->x)), hi = fmaxf(a->x, fmaxf(b->x, c->x));
        float top = fminf(a->y, fminf(b->y, c->y)), bot = fmaxf(a->y, fmaxf(b->y, c->y));
        if(lo < 0) { m = clip_edge(p, m, q, 0, 0.0f, -1.0f); MV *t = p; p = q; q = t; }
        if(hi > 640.0f) { m = clip_edge(p, m, q, 0, 640.0f, 1.0f); MV *t = p; p = q; q = t; }
        if(top < view_y0) { m = clip_edge(p, m, q, 1, view_y0, -1.0f); MV *t = p; p = q; q = t; }
        if(bot > view_y1) { m = clip_edge(p, m, q, 1, view_y1, 1.0f); MV *t = p; p = q; q = t; }
        for(int k = 1; k + 1 < m; k++) {
            out[n][0] = p[0]; out[n][1] = p[k]; out[n][2] = p[k + 1];
            n++;
        }
    }
    if(!n) return true;
    if(!compiled) {
        compiled = true;
        pvr_mod_compile(&open_hdr, PVR_LIST_OP_MOD, PVR_MODIFIER_OTHER_POLY, PVR_CULLING_NONE);
        pvr_mod_compile(&close_hdr, PVR_LIST_OP_MOD, PVR_MODIFIER_INCLUDE_LAST_POLY, PVR_CULLING_NONE);
    }
    pvr_prim(&open_hdr, sizeof(open_hdr));
    for(int t = 0; t < n; t++) {
        if(t == n - 1) pvr_prim(&close_hdr, sizeof(close_hdr));
        send_mod_tri(&out[t][0], &out[t][1], &out[t][2]);
    }
    sent_hdr = NULL;
    rstats.tris += n;
    return true;
}

void r_hdr(const pvr_poly_hdr_t *h) {
    cur_hdr = h;
}

#ifdef ENG_TEX_CHECK
/* Test builds: a pooled texture the set's list leaves out draws
   untextured, so name it (once) for adding to the set. */
static void check_resident(const pvr_poly_hdr_t *h) {
    static uint8_t warned[ENG_TEX_COUNT];
    uintptr_t o = (uintptr_t)h - (uintptr_t)&headers[0].hdr;
    if(o >= sizeof(HeaderSlot) * (size_t)header_count || o % sizeof(HeaderSlot)) return;
    int t = (headers[o / sizeof(HeaderSlot)].key >> 10) - 1;
    if(t < 0 || !tex_pooled[t] || r_textures[t] || warned[t]) return;
    warned[t] = 1;
    printf(ENG_NAME " render: texture %d drawn on " ENG_TEX_SET_NAME " %d is not in its " ENG_TEX_SET_NAME "_textures\n", t, tex_set);
}
#endif

static inline void flush_hdr(void) {
    if(cur_hdr != sent_hdr) {
#ifdef ENG_TEX_CHECK
        check_resident(cur_hdr);
#endif
        PROF_COUNT(PN_HDRS, 1);
        pvr_prim(cur_hdr, sizeof(pvr_poly_hdr_t));
        sent_hdr = cur_hdr;
    }
}

static inline void xform(const RV *in, CV *o) {
    shz_vec4_t r = shz_xmtrx_transform_vec4(shz_vec4_init(in->x, in->y, in->z, 1.0f));
    o->x = r.x;
    o->y = r.y;
    o->w = r.w;
    o->u = in->u;
    o->v = in->v;
    o->c = in->c;
    o->o = 0;
}

static inline unsigned outcode(const CV *o) {
    unsigned code = o->w < NEAR_W ? 16u : 0u;
    if(o->x < 0) code |= 1;
    if(o->x > 640.0f * o->w) code |= 2;
    if(o->y < view_y0 * o->w) code |= 4;
    if(o->y > view_y1 * o->w) code |= 8;
    return code;
}

static inline void emit(const CV *c, uint32_t flags) {
    float inv = shz_invf_fsrra(c->w);
    pvr_vertex_t *d = pvr_dr_target();
    d->flags = flags;
    d->x = c->x * inv;
    d->y = c->y * inv;
    d->z = inv;
    d->u = c->u;
    d->v = c->v;
    d->argb = c->c;
    d->oargb = c->o;
    pvr_dr_commit(d);
}

static inline CV cv_lerp(const CV *a, const CV *b, float t) {
    CV r;
    r.x = a->x + (b->x - a->x) * t;
    r.y = a->y + (b->y - a->y) * t;
    r.w = a->w + (b->w - a->w) * t;
    r.u = a->u + (b->u - a->u) * t;
    r.v = a->v + (b->v - a->v) * t;
    r.c = color_lerp(a->c, b->c, t);
    r.o = a->o == b->o ? a->o : color_lerp(a->o, b->o, t);
    return r;
}

/* Signed distance to a clip plane in homogeneous space (>= 0 is inside). */
static inline float plane_dist(const CV *v, int plane) {
    switch(plane) {
        case 0: return v->w - NEAR_W;
        case 1: return v->y - view_y0 * v->w;
        default: return view_y1 * v->w - v->y;
    }
}

static inline void emit_tri(const CV *a, const CV *b, const CV *c) {
    flush_hdr();
    emit(a, PVR_CMD_VERTEX);
    emit(b, PVR_CMD_VERTEX);
    emit(c, PVR_CMD_VERTEX_EOL);
    rstats.tris++;
}

/* Clip against the near plane and, in a split screen, the viewport's top
   and bottom, then emit the polygon as a fan. */
static void clip_tri(const CV *a, const CV *b, const CV *c) {
    CV buf[2][9];
    int n = 3, cur = 0;
    buf[0][0] = *a;
    buf[0][1] = *b;
    buf[0][2] = *c;
    for(int plane = 0; plane < 3; plane++) {
        if(plane > 0 && !(clip_mask & 4)) break;
        const CV *in = buf[cur];
        CV *out = buf[cur ^ 1];
        int m = 0;
        for(int i = 0; i < n; i++) {
            const CV *s = &in[i], *e = &in[(i + 1) % n];
            float ds = plane_dist(s, plane), de = plane_dist(e, plane);
            if(ds >= 0) out[m++] = *s;
            if((ds >= 0) != (de >= 0) && m < 9) {
                out[m] = cv_lerp(s, e, ds / (ds - de));
                if(plane == 0) out[m].w = NEAR_W;
                m++;
            }
        }
        n = m;
        cur ^= 1;
        if(n < 3) return;
    }
    const CV *p = buf[cur];
    for(int i = 1; i + 1 < n; i++)
        emit_tri(&p[0], &p[i], &p[i + 1]);
}

#ifdef ENG_XF_CHECK
/* Checks the assembly against the C it replaced: every staged vertex and
   code, and every triangle decision (xform.S must match bit for bit). */
uint32_t xf_checked, xf_mismatch;

static void check_stage(const RV *v, int n, uint32_t codes) {
    unsigned and_code = 31, or_code = 0;
    for(int i = 0; i < n; i++) {
        CV c;
        xform(&v[i], &c);
        unsigned code = outcode(&c);
        and_code &= code;
        or_code |= code;
        xf_checked++;
        if(stage_code[i] != code) {
            xf_mismatch++;
            continue;
        }
        if(c.w < NEAR_W) continue;
        float inv = shz_invf_fsrra(c.w);
        pvr_vertex_t e;
        e.flags = PVR_CMD_VERTEX;
        e.x = c.x * inv;
        e.y = c.y * inv;
        e.z = inv;
        e.u = c.u;
        e.v = c.v;
        e.argb = c.c;
        e.oargb = 0;
        if(memcmp(&e, &stage_pv[i], sizeof(e))) xf_mismatch++;
    }
    if(codes != (and_code | or_code << 8)) xf_mismatch++;
}
#endif

/* spec: each vertex's offset (specular) colour, or NULL for none. */
static inline void strip(const RV *v, const uint32_t *spec, int n) {
    if(n < 3 || n > MAX_STRIP) return;
    uint32_t codes = eng_xf_stage(v, n, stage_pv, &xf);
#ifdef ENG_XF_CHECK
    check_stage(v, n, codes);
#endif
    if(spec)
        for(int i = 0; i < n; i++) stage_pv[i].oargb = spec[i];
    unsigned and_code = codes & 0xff, or_code = codes >> 8;
    PROF_COUNT(PN_SVERTS, n);
    if(and_code & 16) { PROF_COUNT(PN_SCULL, 1); return; }
    if(!(or_code & 16) && (and_code & 15)) { PROF_COUNT(PN_SCULL, 1); return; }
    if(or_code & clip_mask) {
        PROF_COUNT(PN_SCLIP, 1);
        /* Triangle by triangle; only those crossing the near plane go back
           to C, re-transformed from the source vertices. This whole path
           is 0.16-0.19 ms a frame in both games on the console
           (2026-11-10); sending each run of unclipped triangles as one
           strip, as the GTA III port's clipper keeps its strips, took
           0.03 ms off DreamKarts and nothing off Ridgeline, and was left
           out. */
        for(int i = 0; i + 2 < n; i++) {
            unsigned ca = stage_code[i], cb = stage_code[i + 1], cc = stage_code[i + 2];
            if(ca & cb & cc) continue;
            if((ca | cb | cc) & clip_mask) {
                CV ta, tb, tc;
                xform(&v[i], &ta);
                xform(&v[i + 1], &tb);
                xform(&v[i + 2], &tc);
                if(spec) {
                    ta.o = spec[i];
                    tb.o = spec[i + 1];
                    tc.o = spec[i + 2];
                }
                clip_tri(&ta, &tb, &tc);
            }
            else {
                flush_hdr();
                eng_sq_run(&stage_pv[i], 3);
                rstats.tris++;
            }
        }
        return;
    }
    flush_hdr();
    eng_sq_run(stage_pv, n);
    rstats.tris += n - 2;
    rstats.verts += n;
    PROF_COUNT(PN_SEMIT, n);
}

void r_strip(const RV *v, int n) {
    strip(v, NULL, n);
}

void r_strip_spec(const RV *v, const uint32_t *spec, int n) {
    strip(v, spec, n);
}

/* Where a sphere lies against the clip planes r_strip tests each vertex
   against: SPHERE_OUT if wholly outside one of them, SPHERE_IN if wholly
   inside all five, else SPHERE_CROSS. The planes are those of the
   outcodes in view space (x right, y up, z forward):
     X >= 0           FX x + CX z
     X <= 640 W       (640 - CX) z - FX x
     Y >= y0 W        -F y + (CY - y0) z
     Y <= y1 W        F y + (y1 - CY) z
     W >= near        z - near
   Each margin is far wider than the rounding of FTRV or of this test, so
   SPHERE_OUT strips are ones r_strip would cull (or skip triangle by
   triangle) and SPHERE_IN strips ones it would send whole. */
enum { SPHERE_IN, SPHERE_OUT, SPHERE_CROSS,
#ifdef ENG_CROSS_EMIT
       /* Across the screen's edge but wholly beyond the near plane: no
          triangle of it needs clipping, so it can be sent as SPHERE_IN
          strips are (r_strip_bounded). */
       SPHERE_SIDE
#endif
};

static int sphere_class(V3 c, float radius) {
    V3 d = vsub(c, r_cam.pos);
    float x = vdot(d, r_cam.right), y = vdot(d, r_cam.up), z = vdot(d, r_cam.fwd);
    float F = cam_f, FX = cam_fx;
    float mag = fabsf(x) + fabsf(y) + fabsf(z) + radius;
    float v[5] = {FX * x + view_cx * z, (640.0f - view_cx) * z - FX * x, -F * y + (view_cy - view_y0) * z,
                  F * y + (view_y1 - view_cy) * z, z - NEAR_W};
    bool inside = true;
#ifdef ENG_CROSS_EMIT
    bool near_in = false;
#endif
    for(int p = 0; p < 5; p++) {
        float g = p < 4 ? plane_g[p] : 1.0f;
        float m = g * (radius * 1.01f + mag * 1e-4f + 0.01f);
        if(v[p] < -m) return SPHERE_OUT;
        if(v[p] < m) inside = false;
#ifdef ENG_CROSS_EMIT
        else if(p == 4) near_in = true;
#endif
    }
#ifdef ENG_CROSS_EMIT
    /* (not in a split screen, where the viewport's edges clip too) */
    if(!inside && near_in && clip_mask == 16u) return SPHERE_SIDE;
#endif
    return inside ? SPHERE_IN : SPHERE_CROSS;
}

void r_strip_bounded(const RV *v, int n, V3 c, float radius) {
    if(n < 3 || n > MAX_STRIP) return;
    PROF_COUNT(PN_STRIPS, 1);
    int cls = sphere_class(c, radius);
#ifdef ENG_XF_CHECK
    if(cls != SPHERE_CROSS) {
        /* The vertex outcodes must agree with the sphere. */
        uint32_t codes = eng_xf_stage(v, n, stage_pv, &xf);
        unsigned and_code = codes & 0xff, or_code = codes >> 8;
        extern uint32_t xf_checked, xf_mismatch;
        xf_checked++;
        if(cls == SPHERE_IN && or_code != 0) xf_mismatch++;
#ifdef ENG_CROSS_EMIT
        if(cls == SPHERE_SIDE && (or_code & 16)) xf_mismatch++;   /* no vertex may reach the near plane */
#endif
        if(cls == SPHERE_OUT && and_code == 0) {
            /* No plane has every vertex outside: every triangle must
               still share one. */
            for(int i = 0; i + 2 < n; i++)
                if(!(stage_code[i] & stage_code[i + 1] & stage_code[i + 2])) {
                    xf_mismatch++;
                    break;
                }
        }
    }
#endif
    if(cls == SPHERE_OUT) {
        PROF_COUNT(PN_SOUT, 1);
        return;
    }
    if(cls == SPHERE_CROSS) {
        r_strip(v, n);
        return;
    }
    PROF_COUNT(PN_SIN, 1);
    PROF_COUNT(PN_SVERTS, n);
    flush_hdr();
    eng_xf_emit(v, n);
    rstats.tris += n - 2;
    rstats.verts += n;
    PROF_COUNT(PN_SEMIT, n);
}

/* The sphere culls, then the strip goes the staged way whether or not it
   is wholly on screen: eng_xf_emit's fast path writes no offset colour. */
void r_strip_bounded_spec(const RV *v, int n, V3 c, float radius, void (*fill)(const RV *, int, uint32_t *)) {
    static uint32_t spec[MAX_STRIP];
    if(n < 3 || n > MAX_STRIP) return;
    PROF_COUNT(PN_STRIPS, 1);
    if(sphere_class(c, radius) == SPHERE_OUT) {
        PROF_COUNT(PN_SOUT, 1);
        return;
    }
    fill(v, n, spec);
    strip(v, spec, n);
}

void r_quad(const RV *a, const RV *b, const RV *c, const RV *d) {
    RV q[4] = {*a, *b, *c, *d};
    r_strip(q, 4);
}

#ifdef ENG_XF_CHECK
/* The C triangle decisions eng_sq_tris must reproduce: sent, back faces. */
static void check_tris(const uint16_t *idx, int ntri, bool cull, uint32_t sent, uint32_t back) {
    uint32_t s = 0, b = 0;
    for(int t = 0; t < ntri; t++) {
        unsigned a = idx[t * 3], bb = idx[t * 3 + 1], c = idx[t * 3 + 2];
        unsigned ca = stage_code[a], cb = stage_code[bb], cc = stage_code[c];
        if(ca & cb & cc) continue;
        if((ca | cb | cc) & clip_mask) break;
        const pvr_vertex_t *pa = &stage_pv[a], *pb = &stage_pv[bb], *pc = &stage_pv[c];
        if(cull) {
            float area = (pb->x - pa->x) * (pc->y - pa->y) - (pb->y - pa->y) * (pc->x - pa->x);
            if(area <= 0) { b++; continue; }
        }
        s++;
    }
    if(s != sent || b != back) xf_mismatch++;
}

/* The C eng_xf_pos must reproduce: each position's projection, bit for
   bit, and the AND and OR of the outcodes. */
static void check_pos(const float (*pos)[4], int n, uint32_t codes) {
    unsigned and_code = 31, or_code = 0;
    for(int i = 0; i < n; i++) {
        CV c;
        xform(&(RV){pos[i][0], pos[i][1], pos[i][2], 0, 0, 0}, &c);
        unsigned code = outcode(&c);
        and_code &= code;
        or_code |= code;
        xf_checked++;
        float inv = shz_invf_fsrra(c.w), e[3] = {c.x * inv, c.y * inv, inv};
        if(c.w >= NEAR_W && memcmp(e, stage_pos[i], sizeof(e))) xf_mismatch++;
    }
    if(codes != (and_code | or_code << 8)) xf_mismatch++;
}

/* The C eng_sq_strips must reproduce: each strip triangle is a front
   face if its area is positive (counted in sent), else a back face. */
static void check_strips(const uint16_t *s, uint32_t sent, uint32_t back) {
    uint32_t sn = 0, bk = 0;
    for(int n; (n = *s++) != 0; s += n * 2) {
        for(int k = 0; k + 2 < n; k++) {
            const float *pa = stage_pos[s[(k + (k & 1)) * 2] / 16], *pb = stage_pos[s[(k + 1 - (k & 1)) * 2] / 16];
            const float *pc = stage_pos[s[(k + 2) * 2] / 16];
            float area = (pb[0] - pa[0]) * (pc[1] - pa[1]) - (pb[1] - pa[1]) * (pc[0] - pa[0]);
            if(area > 0) sn++;
            else bk++;
        }
    }
    if(sn != sent || bk != back) xf_mismatch++;
}
#endif

/* A mesh's vertex i as an RV: from the RV array, or a KV and its colour
   with u = v = 0. */
static inline RV mesh_vertex(const RV *v, const KV *kv, const uint32_t *col, int i) {
    if(v) return v[i];
    return (RV){kv[i].x, kv[i].y, kv[i].z, 0, 0, col[kv[i].group]};
}

static void mesh_draw(const RV *v, const KV *kv, const uint32_t *col, int nv, const uint16_t *idx, int ni,
                      bool cull) {
    if(nv > MAX_MESH_VERTS) nv = MAX_MESH_VERTS;
    if(nv < 1) return;
    PROF_BEGIN(pm);
    /* Only the projected vertex is kept; the rare triangles that need
       near-plane clipping re-transform their corners (XMTRX still holds
       this mesh's matrix). */
    uint32_t codes;
    if(v) codes = eng_xf_stage(v, nv, stage_pv, &xf);
    else {
        xf.col = col;
        codes = eng_xf_stage_kv(kv, nv, stage_pv, &xf);
    }
    (void)codes;   /* the triangle tests read stage_code; the check build reads codes */
#ifdef ENG_XF_CHECK
    {
        static RV tmp[MAX_MESH_VERTS];
        for(int i = 0; i < nv; i++) tmp[i] = mesh_vertex(v, kv, col, i);
        check_stage(tmp, nv, codes);
    }
#endif
    rstats.verts += nv;
    PROF_COUNT(PN_MVERTS, nv);
    PROF_LAP(PS_MXFORM, pm);
    flush_hdr();
    MeshSubmit ms = {stage_pv, stage_code, clip_mask, 0, 0};
    int ntri = ni / 3;
    for(int t = 0; t < ntri;) {
#ifdef ENG_XF_CHECK
        uint32_t sent0 = ms.sent, back0 = ms.back;
#endif
        int done = eng_sq_tris(&ms, idx + t * 3, ntri - t, cull);
#ifdef ENG_XF_CHECK
        check_tris(idx + t * 3, ntri - t, cull, ms.sent - sent0, ms.back - back0);
#endif
        t += done;
        if(t >= ntri) break;
        /* Triangle t crosses the near plane. */
        RV a = mesh_vertex(v, kv, col, idx[t * 3]), b = mesh_vertex(v, kv, col, idx[t * 3 + 1]),
           c = mesh_vertex(v, kv, col, idx[t * 3 + 2]);
        CV ta, tb, tc;
        xform(&a, &ta);
        xform(&b, &tb);
        xform(&c, &tc);
        clip_tri(&ta, &tb, &tc);
        t++;
    }
    rstats.tris += ms.sent;
    PROF_COUNT(PN_MTRIS, ms.sent);
    PROF_COUNT(PN_MBACK, ms.back);
    PROF_LAP(PS_MSUBMIT, pm);
}

void r_mesh(const RV *v, int nv, const uint16_t *idx, int ni, bool cull) {
    mesh_draw(v, NULL, NULL, nv, idx, ni, cull);
}

void r_mesh_kv(const KMesh *m, const uint32_t *col) {
    if(m->npos > MAX_MESH_VERTS) return;
    PROF_BEGIN(pm);
    uint32_t codes = eng_xf_pos(m->pos, m->npos, stage_pos, &xf);
#ifdef ENG_XF_CHECK
    check_pos(m->pos, m->npos, codes);
#endif
    PROF_LAP(PS_MXFORM, pm);
    if(codes >> 8) {
        /* A vertex outside a clip plane: triangle by triangle, each one
           skipped, clipped or sent. */
        mesh_draw(NULL, m->v, col, m->nv, m->idx, m->ni, true);
        return;
    }
    PROF_COUNT(PN_MVERTS, m->npos);
    flush_hdr();
    StripSubmit ss = {stage_pos, col, 0, 0};
    eng_sq_strips(&ss, m->strips);
#ifdef ENG_XF_CHECK
    check_strips(m->strips, ss.sent, ss.back);
#endif
    rstats.verts += m->npos;
    rstats.tris += ss.sent;
    PROF_COUNT(PN_MTRIS, ss.sent);
    PROF_COUNT(PN_MBACK, ss.back);
    PROF_LAP(PS_MSUBMIT, pm);
}

/* A vertex already on the screen, straight to the TA. */
static inline void emit2d(float x, float y, float z, float u, float v, uint32_t c, uint32_t flags) {
    pvr_vertex_t *d = pvr_dr_target();
    d->flags = flags;
    d->x = x;
    d->y = y;
    d->z = z;
    d->u = u;
    d->v = v;
    d->argb = c;
    d->oargb = 0;
    pvr_dr_commit(d);
}

/* A camera-facing quad lies at one depth, so one FTRV of its centre and
   its size on screen at that depth give all four corners, straight to the
   TA: no world-space corners, and one projection instead of four.
   Console, 2026-11-13: 495 -> 120 cycles a billboard in Ridgeline and
   510 -> 198 in DreamKarts, against four corners through r_strip. */
void r_billboard(V3 c, float w, float h, float rot, float u0, float v0, float u1, float v1, uint32_t col) {
    shz_vec4_t p = shz_xmtrx_transform_vec4(shz_vec4_init(c.x, c.y, c.z, 1.0f));
    PROF_COUNT(PN_SVERTS, 4);
    if(p.w < NEAR_W) {
        PROF_COUNT(PN_SCULL, 1);
        return;
    }
    float inv = shz_invf_fsrra(p.w), k = cam_f * inv;
    float sx = p.x * inv, sy = p.y * inv;
    /* Across the quad and up it, in pixels (screen y runs down). */
    float ax = w * k, ay = 0, bx = 0, by = h * k;
    if(rot != 0) {
        shz_sincos_t sc = shz_sincosf(rot);
        ay = ax * sc.sin;
        ax *= sc.cos;
        bx = -by * sc.sin;
        by *= sc.cos;
    }
    ax *= hsqueeze;
    bx *= hsqueeze;
    float ex = fabsf(ax) + fabsf(bx), ey = fabsf(ay) + fabsf(by);
    if(sx + ex < 0 || sx - ex > 640.0f || sy + ey < view_y0 || sy - ey > view_y1) {
        PROF_COUNT(PN_SCULL, 1);
        return;
    }
    flush_hdr();
    emit2d(sx - ax + bx, sy + ay - by, inv, u0, v0, col, PVR_CMD_VERTEX);
    emit2d(sx + ax + bx, sy - ay - by, inv, u1, v0, col, PVR_CMD_VERTEX);
    emit2d(sx - ax - bx, sy + ay + by, inv, u0, v1, col, PVR_CMD_VERTEX);
    emit2d(sx + ax - bx, sy - ay + by, inv, u1, v1, col, PVR_CMD_VERTEX_EOL);
    rstats.tris += 2;
    rstats.verts += 4;
    PROF_COUNT(PN_SEMIT, 4);
}

RClipVec r_clip_vec(V3 d) {
    shz_vec4_t p = shz_xmtrx_transform_vec4(shz_vec4_init(d.x, d.y, d.z, 0.0f));
    return (RClipVec){p.x, p.y, p.w};
}

/* A quad across the near plane, or behind it: clipped as r_strip clips, a
   triangle at a time. Rare, and kept out of the path the rest take. */
static __attribute__((noinline, cold)) void quad_edges_near(float px, float py, float pw, const RQuadE *q) {
    float xl = px - q->a.x, yl = py - q->a.y, wl = pw - q->a.w;
    float xr = px + q->a.x, yr = py + q->a.y, wr = pw + q->a.w;
    CV c[4] = {{xl + q->t.x, yl + q->t.y, wl + q->t.w, q->u0, q->v0, q->top, 0},
               {xr + q->t.x, yr + q->t.y, wr + q->t.w, q->u1, q->v0, q->top, 0},
               {xl, yl, wl, q->u0, q->v1, q->foot, 0},
               {xr, yr, wr, q->u1, q->v1, q->foot, 0}};
    PROF_COUNT(PN_SCLIP, 1);
    clip_tri(&c[0], &c[1], &c[2]);
    clip_tri(&c[1], &c[2], &c[3]);
}

/* Console, 2026-11-13: Ridgeline's grass 910 -> 801 us a frame against
   joined strips through r_strip, and DreamKarts' palms 492 -> 341 cycles
   each (r_billboard_y). Batching the quads was no quicker than a call
   each. A quad off the screen is sent all the same and left to the TA. */
void r_quad_edges(const RQuadE *q) {
    shz_vec4_t p = shz_xmtrx_transform_vec4(shz_vec4_init(q->base.x, q->base.y, q->base.z, 1.0f));
    float xl = p.x - q->a.x, yl = p.y - q->a.y, wl = p.w - q->a.w;
    float xr = p.x + q->a.x, yr = p.y + q->a.y, wr = p.w + q->a.w;
    float wtl = wl + q->t.w, wtr = wr + q->t.w;
    PROF_COUNT(PN_SVERTS, 4);
    if(wl < NEAR_W || wr < NEAR_W || wtl < NEAR_W || wtr < NEAR_W) {
        quad_edges_near(p.x, p.y, p.w, q);
        return;
    }
    float xtl = xl + q->t.x, ytl = yl + q->t.y, xtr = xr + q->t.x, ytr = yr + q->t.y;
    float il = shz_invf_fsrra(wl), ir = shz_invf_fsrra(wr), itl = shz_invf_fsrra(wtl), itr = shz_invf_fsrra(wtr);
    flush_hdr();
    emit2d(xtl * itl, ytl * itl, itl, q->u0, q->v0, q->top, PVR_CMD_VERTEX);
    emit2d(xtr * itr, ytr * itr, itr, q->u1, q->v0, q->top, PVR_CMD_VERTEX);
    emit2d(xl * il, yl * il, il, q->u0, q->v1, q->foot, PVR_CMD_VERTEX);
    emit2d(xr * ir, yr * ir, ir, q->u1, q->v1, q->foot, PVR_CMD_VERTEX_EOL);
    rstats.tris += 2;
    rstats.verts += 4;
    PROF_COUNT(PN_SEMIT, 4);
}

void r_billboard_y(V3 b, float w, float h, float u0, float v0, float u1, float v1, uint32_t col) {
    V3 rt = vnorm(v3(r_cam.right.x, 0, r_cam.right.z));
    RQuadE q = {b, r_clip_vec(vscale(rt, w)), r_clip_vec(v3(0, h, 0)), u0, v0, u1, v1, col, col};
    r_quad_edges(&q);
}

void r_streak_ex(V3 a, V3 b, float width_a, float width_b, uint32_t col_a, uint32_t col_b,
                 float v_a, float v_b) {
    float ax, ay, aw, bx, by, bw;
    if(!r_project(a, &ax, &ay, &aw) || !r_project(b, &bx, &by, &bw)) return;
    if(ay < view_y0 + 2 || ay > view_y1 - 2 || by < view_y0 + 2 || by > view_y1 - 2) return;
    float dx = bx - ax, dy = by - ay;
    float len = sqrtf(dx * dx + dy * dy);
    if(len < 0.5f) {
        dx = 1;
        dy = 0;
        len = 1;
    }
    float wa = clampf(width_a * cam_f * aw, 0.8f, 40.0f), wb = clampf(width_b * cam_f * bw, 0.6f, 40.0f);
    float nx = -dy / len * hsqueeze, ny = dx / len;
    flush_hdr();
    const float xs[4] = {ax + nx * wa, ax - nx * wa, bx + nx * wb, bx - nx * wb};
    const float ys[4] = {ay + ny * wa, ay - ny * wa, by + ny * wb, by - ny * wb};
    const float zs[4] = {aw, aw, bw, bw};
    const float us[4] = {0, 1, 0, 1}, vs[4] = {v_a, v_a, v_b, v_b};
    for(int i = 0; i < 4; i++) {
        pvr_vertex_t *d = pvr_dr_target();
        d->flags = i == 3 ? PVR_CMD_VERTEX_EOL : PVR_CMD_VERTEX;
        d->x = xs[i];
        d->y = ys[i];
        d->z = zs[i];
        d->u = us[i];
        d->v = vs[i];
        d->argb = i < 2 ? col_a : col_b;
        d->oargb = 0;
        pvr_dr_commit(d);
    }
    rstats.tris += 2;
}

void r_streak(V3 a, V3 b, float width, uint32_t col_a, uint32_t col_b) {
    r_streak_ex(a, b, width, width, col_a, col_b, 0.5f, 0.5f);
}

/* 2D in an anamorphic picture: squeezed towards the centre by the same
   amount as the 3D, so it keeps its shape once the display stretches it
   back out. Quads that cover the full width (backdrops, fades, banners)
   stay full width. */
static inline float x2d(float x) {
    return hsqueeze == 1.0f ? x : 320.0f + (x - 320.0f) * hsqueeze;
}

static inline void squeeze_span(float *x0, float *x1) {
    if(hsqueeze == 1.0f || (fminf(*x0, *x1) <= 0.0f && fmaxf(*x0, *x1) >= 640.0f)) return;
    *x0 = x2d(*x0);
    *x1 = x2d(*x1);
}

float r_screen_to_2d(float sx) {
    return hsqueeze == 1.0f ? sx : 320.0f + (sx - 320.0f) / hsqueeze;
}

void r_quad2d(float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1,
              uint32_t col, float z) {
    squeeze_span(&x0, &x1);
    flush_hdr();
    emit2d(x0, y0, z, u0, v0, col, PVR_CMD_VERTEX);
    emit2d(x1, y0, z, u1, v0, col, PVR_CMD_VERTEX);
    emit2d(x0, y1, z, u0, v1, col, PVR_CMD_VERTEX);
    emit2d(x1, y1, z, u1, v1, col, PVR_CMD_VERTEX_EOL);
    rstats.tris += 2;
}

void r_quad2d_grad(float x0, float y0, float x1, float y1, uint32_t top, uint32_t bottom, float z) {
    squeeze_span(&x0, &x1);
    flush_hdr();
    emit2d(x0, y0, z, 0, 0, top, PVR_CMD_VERTEX);
    emit2d(x1, y0, z, 1, 0, top, PVR_CMD_VERTEX);
    emit2d(x0, y1, z, 0, 1, bottom, PVR_CMD_VERTEX);
    emit2d(x1, y1, z, 1, 1, bottom, PVR_CMD_VERTEX_EOL);
    rstats.tris += 2;
}

void r_tri2d(float x0, float y0, float x1, float y1, float x2, float y2,
             uint32_t c0, uint32_t c1, uint32_t c2, float z) {
    flush_hdr();
    emit2d(x2d(x0), y0, z, 0, 0, c0, PVR_CMD_VERTEX);
    emit2d(x2d(x1), y1, z, 1, 0, c1, PVR_CMD_VERTEX);
    emit2d(x2d(x2), y2, z, 0, 1, c2, PVR_CMD_VERTEX_EOL);
    rstats.tris++;
}

void r_quad2d_pts(const float *xy, const float *uv, const uint32_t *col, float z) {
    flush_hdr();
    for(int i = 0; i < 4; i++)
        emit2d(x2d(xy[i * 2]), xy[i * 2 + 1], z, uv[i * 2], uv[i * 2 + 1], col[i],
               i == 3 ? PVR_CMD_VERTEX_EOL : PVR_CMD_VERTEX);
    rstats.tris += 2;
}
