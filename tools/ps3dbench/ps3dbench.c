/*
 * ps3dbench.c - phase 0 of PS3D (Crowd Runner on the Pi's GPU): can the V3D
 * draw a whole Crowd Runner frame, textured and in 3D, and hand it back to
 * the emulator inside the frame budget?
 *
 * It draws, off-screen on the GPU (GBM + EGL + GLES 3.0, no display), the
 * load of the busiest Crowd Runner frame seen so far:
 *   - a sky gradient and a textured ground plane to the horizon (mipmapped,
 *     trilinear) - road and the element round it in one;
 *   - N animated figures (default 1200), each a 3D soldier of boxes
 *     (head, torso, arms, legs: 120 triangles) walking - limbs swung in
 *     the vertex shader by a per-figure phase - textured and lit, drawn in
 *     one instanced call, with depth;
 *   - 5 giants (the same model, 12x) stamping;
 *   - G gates (default 64): textured boxes with depth.
 * Then it reads the frame back and copies it into a screen-sized buffer in
 * the fVDI 32bpp format (00 RR GG BB) - the shader writes the channels in
 * that order, so the copy is a plain memcpy - which is what the emulator
 * will do into the window's visible rectangles.
 *
 * It times each part over many frames and prints the averages and the
 * worst, and whether a frame fits 33.3 ms (30 fps) and 16.7 ms (60 fps).
 * Two readbacks are timed: glReadPixels straight (the GPU finishes, then
 * the copy) and through a pixel buffer object a frame behind (the GPU
 * draws frame n while the CPU takes frame n-1 - the pipelined shape PS3D
 * would use).
 *
 *   ./ps3dbench [WxH] [figures] [frames] [gates]
 *       default 1904x1000 1200 300 64
 *
 * Env:
 *   PS3D_DRI=/dev/dri/renderD128   the GPU node (default: that, then card0)
 *   PS3D_CPU=1                      pin to this core (default 1: the
 *                                   emulator owns 2 and 3); -1 = no pin
 *   PS3D_DUMP=frame.ppm             write the last frame out to look at
 * Without a DRI node (a PC, a container) it falls back to Mesa's
 * surfaceless platform - software - which checks it works, not its speed.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>
#include <time.h>
#include <fcntl.h>
#include <unistd.h>
#include <sched.h>

#include <gbm.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>

static int W = 1904, H = 1000, NFIG = 1200, NFRAMES = 300, NGATE = 64;

static double now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static void die(const char *m)
{
    fprintf(stderr, "ps3dbench: %s\n", m);
    exit(1);
}

/* ----------------------------------------------------------- context ---- */
static EGLDisplay dpy;

static void gl_init(void)
{
    const char *node = getenv("PS3D_DRI");
    const char *nodes[] = { node, "/dev/dri/renderD128", "/dev/dri/card0" };
    int fd = -1;
    for (unsigned i = 0; i < 3 && fd < 0; i++)
        if (nodes[i] && *nodes[i])
            fd = open(nodes[i], O_RDWR | O_CLOEXEC);

    PFNEGLGETPLATFORMDISPLAYEXTPROC getdpy =
        (PFNEGLGETPLATFORMDISPLAYEXTPROC) eglGetProcAddress("eglGetPlatformDisplayEXT");
    if (!getdpy)
        die("no eglGetPlatformDisplayEXT");
    if (fd >= 0) {
        struct gbm_device *gbm = gbm_create_device(fd);
        if (!gbm)
            die("gbm_create_device failed");
        dpy = getdpy(EGL_PLATFORM_GBM_KHR, gbm, NULL);
    } else {
        fprintf(stderr, "ps3dbench: no DRI node - Mesa surfaceless (software: "
                        "checks it works, not how fast)\n");
        dpy = getdpy(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
    }
    EGLint maj, min;
    if (dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, &maj, &min))
        die("eglInitialize failed");
    if (!eglBindAPI(EGL_OPENGL_ES_API))
        die("eglBindAPI failed");
    static const EGLint cfg_attr[] = { EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
                                       EGL_SURFACE_TYPE, 0, EGL_NONE };
    EGLConfig cfg = 0;
    EGLint n = 0;
    eglChooseConfig(dpy, cfg_attr, &cfg, 1, &n);   /* none needed: surfaceless */
    static const EGLint ctx_attr[] = { EGL_CONTEXT_MAJOR_VERSION, 3, EGL_NONE };
    EGLContext ctx = eglCreateContext(dpy, n ? cfg : EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, ctx_attr);
    if (ctx == EGL_NO_CONTEXT)
        die("no GLES 3 context");
    if (!eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx))
        die("eglMakeCurrent (surfaceless) failed");
    printf("GL: %s / %s / %s\n", glGetString(GL_VENDOR), glGetString(GL_RENDERER),
           glGetString(GL_VERSION));
}

static GLuint shader(GLenum type, const char *src)
{
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    GLint ok;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[2048];
        glGetShaderInfoLog(s, sizeof log, NULL, log);
        fprintf(stderr, "%s\n", log);
        die("shader compile failed");
    }
    return s;
}

static GLuint program(const char *vs, const char *fs)
{
    GLuint p = glCreateProgram();
    glAttachShader(p, shader(GL_VERTEX_SHADER, vs));
    glAttachShader(p, shader(GL_FRAGMENT_SHADER, fs));
    glLinkProgram(p);
    GLint ok;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok)
        die("program link failed");
    return p;
}

/* every fragment shader ends the same way: (0, R, G, B) in the R G B A
 * channels, so the bytes read back are 00 RR GG BB - fVDI's 32bpp order */
#define OUT_FVDI "o = vec4(0.0, c.r, c.g, c.b);\n"

/* --------------------------------------------------------- textures ---- */
static GLuint texture(int n, unsigned seed, int kind)
{
    uint8_t *p = malloc((size_t) n * n * 4);
    for (int y = 0; y < n; y++)
        for (int x = 0; x < n; x++) {
            unsigned h = (unsigned) (x * 73856093u ^ y * 19349663u ^ seed * 83492791u);
            h ^= h >> 13;
            h *= 0x5bd1e995u;
            h ^= h >> 15;
            int v = (int) (h & 63);
            uint8_t *q = p + ((size_t) y * n + x) * 4;
            if (kind == 0) {            /* cobbles: cells with dark joints */
                int cx = x % 32, cy = y % 32;
                int edge = cx < 3 || cy < 3;
                q[0] = (uint8_t) (edge ? 40 : 110 + v);
                q[1] = (uint8_t) (edge ? 38 : 104 + v);
                q[2] = (uint8_t) (edge ? 36 : 96 + v);
            } else if (kind == 1) {     /* armour: steel with rivets */
                q[0] = (uint8_t) (150 + v);
                q[1] = (uint8_t) (156 + v);
                q[2] = (uint8_t) (170 + v);
            } else {                    /* gate frame: gold and blue */
                int frame = x < n / 8 || y < n / 8 || x > n * 7 / 8 || y > n * 7 / 8;
                q[0] = (uint8_t) (frame ? 200 + v / 2 : 60 + v);
                q[1] = (uint8_t) (frame ? 170 + v / 2 : 160 + v);
                q[2] = (uint8_t) (frame ? 90 : 220);
            }
            q[3] = 255;
        }
    GLuint t;
    glGenTextures(1, &t);
    glBindTexture(GL_TEXTURE_2D, t);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, n, n, 0, GL_RGBA, GL_UNSIGNED_BYTE, p);
    glGenerateMipmap(GL_TEXTURE_2D);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
    free(p);
    return t;
}

/* ------------------------------------------------------------ scene ---- */
/*
 * Camera: behind and above the squad looking down the track, as the game.
 * World units: the track is 20 wide, runs to z = 400; y up. Projection
 * flips y so row 0 of the read-back is the top of the screen.
 */
static void perspective(float *m, float fov, float asp, float n, float f)
{
    float t = 1.0f / tanf(fov / 2);
    memset(m, 0, 16 * sizeof *m);
    m[0] = t / asp;
    m[5] = -t;                          /* flipped: top row first */
    m[10] = (f + n) / (n - f);
    m[11] = -1;
    m[14] = 2 * f * n / (n - f);
}

static void viewproj(float *vp)
{
    /* camera at (0, 9, -14) looking at (0, 0, 30): a fixed tilt */
    float p[16], v[16] = { 0 };
    perspective(p, 0.9f, (float) W / H, 0.5f, 600.0f);
    float ex = 0, ey = 9, ez = -14, tx = 0, ty = 0, tz = 30;
    float fx = tx - ex, fy = ty - ey, fz = tz - ez;
    float fl = sqrtf(fx * fx + fy * fy + fz * fz);
    fx /= fl; fy /= fl; fz /= fl;
    float sx = -fz, sy = 0, sz = fx;    /* side = f x up(0,1,0) */
    float sl = sqrtf(sx * sx + sz * sz);
    sx /= sl; sz /= sl;
    float ux = sy * fz - sz * fy, uy = sz * fx - sx * fz, uz = sx * fy - sy * fx;
    v[0] = sx; v[4] = sy; v[8] = sz;
    v[1] = ux; v[5] = uy; v[9] = uz;
    v[2] = -fx; v[6] = -fy; v[10] = -fz;
    v[12] = -(sx * ex + sy * ey + sz * ez);
    v[13] = -(ux * ex + uy * ey + uz * ez);
    v[14] = fx * ex + fy * ey + fz * ez;
    v[15] = 1;
    for (int c = 0; c < 4; c++)
        for (int r = 0; r < 4; r++) {
            float s = 0;
            for (int k = 0; k < 4; k++)
                s += p[k * 4 + r] * v[c * 4 + k];
            vp[c * 4 + r] = s;
        }
}

/* a box as 12 triangles: position, normal, uv, bone */
typedef struct { float p[3], n[3], uv[2], bone; } VTX;

static int add_box(VTX *v, float x0, float y0, float z0, float x1, float y1, float z1, float bone)
{
    static const int f[6][4] = { {0,1,3,2}, {4,6,7,5}, {0,4,5,1}, {2,3,7,6}, {0,2,6,4}, {1,5,7,3} };
    static const float nn[6][3] = { {-1,0,0}, {1,0,0}, {0,-1,0}, {0,1,0}, {0,0,-1}, {0,0,1} };
    float c[8][3];
    for (int i = 0; i < 8; i++) {
        c[i][0] = i & 4 ? x1 : x0;
        c[i][1] = i & 2 ? y1 : y0;
        c[i][2] = i & 1 ? z1 : z0;
    }
    int k = 0;
    for (int s = 0; s < 6; s++) {
        static const int tri[6] = { 0, 1, 2, 0, 2, 3 };
        static const float uv[4][2] = { {0,0}, {1,0}, {1,1}, {0,1} };
        for (int t = 0; t < 6; t++) {
            VTX *q = &v[k++];
            memcpy(q->p, c[f[s][tri[t]]], sizeof q->p);
            memcpy(q->n, nn[s], sizeof q->n);
            q->uv[0] = uv[tri[t]][0];
            q->uv[1] = uv[tri[t]][1];
            q->bone = bone;
        }
    }
    return k;
}

/* the soldier: 10 boxes, 120 triangles; bones 0 body 1/2 arms 3/4 legs */
static int soldier(VTX *v)
{
    int n = 0;
    n += add_box(v + n, -0.35f, 1.0f, -0.2f, 0.35f, 1.8f, 0.2f, 0);  /* torso */
    n += add_box(v + n, -0.2f, 1.85f, -0.2f, 0.2f, 2.25f, 0.2f, 0); /* head */
    n += add_box(v + n, -0.25f, 2.25f, -0.25f, 0.25f, 2.35f, 0.25f, 0); /* helm brim */
    n += add_box(v + n, -0.38f, 0.85f, -0.22f, 0.38f, 1.0f, 0.22f, 0); /* belt */
    n += add_box(v + n, -0.6f, 1.0f, -0.12f, -0.4f, 1.75f, 0.12f, 1); /* arm L */
    n += add_box(v + n, 0.4f, 1.0f, -0.12f, 0.6f, 1.75f, 0.12f, 2);   /* arm R */
    n += add_box(v + n, -0.3f, 0.0f, -0.14f, -0.05f, 0.9f, 0.14f, 3); /* leg L */
    n += add_box(v + n, 0.05f, 0.0f, -0.14f, 0.3f, 0.9f, 0.14f, 4);   /* leg R */
    n += add_box(v + n, -0.32f, 0.0f, -0.05f, -0.03f, 0.12f, 0.3f, 3); /* boot L */
    n += add_box(v + n, 0.03f, 0.0f, -0.05f, 0.32f, 0.12f, 0.3f, 4);   /* boot R */
    return n;
}

static const char *VS_FIG =
    "#version 300 es\n"
    "layout(location=0) in vec3 p; layout(location=1) in vec3 nrm;\n"
    "layout(location=2) in vec2 uv; layout(location=3) in float bone;\n"
    "layout(location=4) in vec4 inst;  /* x z phase scale */\n"
    "layout(location=5) in vec3 tint;\n"
    "uniform mat4 vp; uniform float t;\n"
    "out vec2 v_uv; out vec3 v_tint; out float v_l;\n"
    "void main() {\n"
    "  float ph = t * 6.0 + inst.z;\n"
    "  float sw = sin(ph) * 0.6;\n"
    "  float a = bone == 1.0 || bone == 4.0 ? sw : bone == 2.0 || bone == 3.0 ? -sw : 0.0;\n"
    "  float py = bone >= 3.0 ? 0.9 : 1.75;          /* hip or shoulder */\n"
    "  vec3 q = p; q.y -= py;\n"
    "  float c = cos(a), s = sin(a);\n"
    "  q = vec3(q.x, c * q.y - s * q.z, s * q.y + c * q.z); q.y += py;\n"
    "  vec3 n = bone > 0.0 ? vec3(nrm.x, c * nrm.y - s * nrm.z, s * nrm.y + c * nrm.z) : nrm;\n"
    "  q.y += abs(sin(ph)) * 0.08;                    /* the bob */\n"
    "  vec3 w = q * inst.w + vec3(inst.x, 0.0, inst.y);\n"
    "  gl_Position = vp * vec4(w, 1.0);\n"
    "  v_uv = uv; v_tint = tint;\n"
    "  v_l = 0.45 + 0.55 * max(dot(n, normalize(vec3(-0.4, 0.8, -0.45))), 0.0);\n"
    "}\n";

static const char *FS_TEX =
    "#version 300 es\n"
    "precision mediump float;\n"
    "in vec2 v_uv; in vec3 v_tint; in float v_l;\n"
    "uniform sampler2D tex; out vec4 o;\n"
    "void main() { vec3 c = texture(tex, v_uv).rgb * v_tint * v_l;\n"
    OUT_FVDI "}\n";

static const char *VS_FLAT =
    "#version 300 es\n"
    "layout(location=0) in vec3 p; layout(location=1) in vec3 nrm;\n"
    "layout(location=2) in vec2 uv;\n"
    "uniform mat4 vp; uniform vec2 uvs; uniform vec3 off; uniform vec3 scl;\n"
    "out vec2 v_uv; out vec3 v_tint; out float v_l;\n"
    "void main() { gl_Position = vp * vec4(p * scl + off, 1.0); v_uv = uv * uvs;\n"
    "  v_tint = vec3(1.0);\n"
    "  v_l = 0.45 + 0.55 * max(dot(nrm, normalize(vec3(-0.4, 0.8, -0.45))), 0.0); }\n";

static const char *VS_SKY =
    "#version 300 es\n"
    "layout(location=0) in vec2 p; out float v_y;\n"
    "void main() { gl_Position = vec4(p, 0.9999, 1.0); v_y = p.y; }\n";
static const char *FS_SKY =
    "#version 300 es\n"
    "precision mediump float; in float v_y; out vec4 o;\n"
    "void main() { vec3 c = mix(vec3(0.33, 0.6, 0.95), vec3(0.85, 0.93, 1.0), (v_y + 1.0) * 0.5);\n"
    OUT_FVDI "}\n";

int main(int argc, char **argv)
{
    if (argc > 1 && sscanf(argv[1], "%dx%d", &W, &H) != 2)
        die("usage: ps3dbench [WxH] [figures] [frames] [gates]");
    if (argc > 2) NFIG = atoi(argv[2]);
    if (argc > 3) NFRAMES = atoi(argv[3]);
    if (argc > 4) NGATE = atoi(argv[4]);

    const char *cpu = getenv("PS3D_CPU");
    int core = cpu ? atoi(cpu) : 1;
    if (core >= 0) {
        cpu_set_t set;
        CPU_ZERO(&set);
        CPU_SET(core, &set);
        if (sched_setaffinity(0, sizeof set, &set) == 0)
            printf("pinned to core %d\n", core);
    }

    gl_init();

    /* the frame: colour + depth, no MSAA */
    GLuint fbo, rb[2];
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glGenRenderbuffers(2, rb);
    glBindRenderbuffer(GL_RENDERBUFFER, rb[0]);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, W, H);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb[0]);
    glBindRenderbuffer(GL_RENDERBUFFER, rb[1]);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, W, H);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, rb[1]);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        die("framebuffer incomplete");
    glViewport(0, 0, W, H);

    GLuint p_fig = program(VS_FIG, FS_TEX), p_flat = program(VS_FLAT, FS_TEX);
    GLuint p_sky = program(VS_SKY, FS_SKY);
    GLuint t_ground = texture(1024, 1, 0), t_armour = texture(256, 2, 1), t_gate = texture(256, 3, 2);

    /* meshes */
    static VTX fig[360], box[36];
    int nfig = soldier(fig), nbox = add_box(box, -0.5f, 0, -0.5f, 0.5f, 1, 0.5f, 0);
    VTX ground[6] = {
        { {-300, 0, -20}, {0,1,0}, {0, 0}, 0 }, { {300, 0, -20}, {0,1,0}, {1, 0}, 0 },
        { {300, 0, 600}, {0,1,0}, {1, 1}, 0 }, { {-300, 0, -20}, {0,1,0}, {0, 0}, 0 },
        { {300, 0, 600}, {0,1,0}, {1, 1}, 0 }, { {-300, 0, 600}, {0,1,0}, {0, 1}, 0 } };
    float sky[] = { -1, -1, 1, -1, 1, 1, -1, -1, 1, 1, -1, 1 };

    GLuint vao[4], vbo[5];
    glGenVertexArrays(4, vao);
    glGenBuffers(5, vbo);
    VTX *meshes[3] = { fig, box, ground };
    int counts[3] = { nfig, nbox, 6 };
    for (int i = 0; i < 3; i++) {
        glBindVertexArray(vao[i]);
        glBindBuffer(GL_ARRAY_BUFFER, vbo[i]);
        glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr) (counts[i] * sizeof(VTX)), meshes[i], GL_STATIC_DRAW);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 3, GL_FLOAT, 0, sizeof(VTX), (void *) 0);
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(1, 3, GL_FLOAT, 0, sizeof(VTX), (void *) 12);
        glEnableVertexAttribArray(2);
        glVertexAttribPointer(2, 2, GL_FLOAT, 0, sizeof(VTX), (void *) 24);
        glEnableVertexAttribArray(3);
        glVertexAttribPointer(3, 1, GL_FLOAT, 0, sizeof(VTX), (void *) 32);
    }
    /* per figure: x z phase scale, and a tint - the squad blue near the
     * camera, the swarm red down the track, 5 giants at the far end */
    int ninst = NFIG + 5;
    float *inst = malloc(sizeof(float) * 7 * (size_t) ninst);
    for (int i = 0; i < ninst; i++) {
        float *q = inst + 7 * i;
        if (i < NFIG / 10) {            /* the squad */
            q[0] = (float) ((i % 12) - 6) * 0.9f;
            q[1] = 2.0f + (float) (i / 12) * 0.9f;
            q[4] = 0.4f; q[5] = 0.55f; q[6] = 1.0f;
        } else if (i < NFIG) {          /* the swarm, in rows */
            int k = i - NFIG / 10;
            q[0] = (float) ((k % 16) - 8) * 1.1f;
            q[1] = 25.0f + (float) (k / 16) * 1.6f;
            q[4] = 1.0f; q[5] = 0.45f; q[6] = 0.4f;
        } else {                        /* the giants */
            q[0] = (float) ((i - NFIG) * 5 - 10);
            q[1] = 160.0f;
            q[4] = 0.6f; q[5] = 0.75f; q[6] = 0.5f;
        }
        q[2] = (float) (i * 1.7);
        q[3] = i < NFIG ? 1.0f : 12.0f;
    }
    glBindVertexArray(vao[0]);
    glBindBuffer(GL_ARRAY_BUFFER, vbo[3]);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr) (sizeof(float) * 7 * (size_t) ninst), inst, GL_STATIC_DRAW);
    glEnableVertexAttribArray(4);
    glVertexAttribPointer(4, 4, GL_FLOAT, 0, 28, (void *) 0);
    glVertexAttribDivisor(4, 1);
    glEnableVertexAttribArray(5);
    glVertexAttribPointer(5, 3, GL_FLOAT, 0, 28, (void *) 16);
    glVertexAttribDivisor(5, 1);
    glBindVertexArray(vao[3]);
    glBindBuffer(GL_ARRAY_BUFFER, vbo[4]);
    glBufferData(GL_ARRAY_BUFFER, sizeof sky, sky, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, 0, 8, (void *) 0);

    float vp[16];
    viewproj(vp);

    /* where the frame goes: a screen-sized buffer, as the fVDI screen */
    size_t bytes = (size_t) W * H * 4;
    uint8_t *rbuf = malloc(bytes), *screen = malloc(bytes);
    GLuint pbo[2];
    glGenBuffers(2, pbo);
    for (int i = 0; i < 2; i++) {
        glBindBuffer(GL_PIXEL_PACK_BUFFER, pbo[i]);
        glBufferData(GL_PIXEL_PACK_BUFFER, (GLsizeiptr) bytes, NULL, GL_STREAM_READ);
    }
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);

    double sum[6] = { 0 }, worst[6] = { 0 };
    const char *what[6] = { "draw (GPU, to glFinish)", "read back (glReadPixels)",
                            "copy to screen", "whole frame, plain",
                            "whole frame, pipelined", "  of which CPU busy" };

    for (int pass = 0; pass < 2; pass++)
        for (int f = 0; f < NFRAMES + 10; f++) {
            double t0 = now_ms();
            float t = (float) f / 30.0f;

            glEnable(GL_DEPTH_TEST);
            glDepthMask(GL_TRUE);
            glClear(GL_DEPTH_BUFFER_BIT);
            /* sky, then the ground scrolling under it, then figures, gates */
            glDisable(GL_DEPTH_TEST);
            glUseProgram(p_sky);
            glBindVertexArray(vao[3]);
            glDrawArrays(GL_TRIANGLES, 0, 6);
            glEnable(GL_DEPTH_TEST);

            glUseProgram(p_flat);
            glUniformMatrix4fv(glGetUniformLocation(p_flat, "vp"), 1, 0, vp);
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, t_ground);
            glUniform1i(glGetUniformLocation(p_flat, "tex"), 0);
            glUniform2f(glGetUniformLocation(p_flat, "uvs"), 60, 62);
            glUniform3f(glGetUniformLocation(p_flat, "off"), 0, 0, -fmodf(t * 8, 600.0f / 62));
            glUniform3f(glGetUniformLocation(p_flat, "scl"), 1, 1, 1);
            glBindVertexArray(vao[2]);
            glDrawArrays(GL_TRIANGLES, 0, 6);

            glBindTexture(GL_TEXTURE_2D, t_gate);
            glUniform2f(glGetUniformLocation(p_flat, "uvs"), 1, 1);
            glBindVertexArray(vao[1]);
            for (int g = 0; g < NGATE; g++) {
                float z = fmodf((float) (g / 2) * 12.0f - t * 8, 400.0f) + 6;
                glUniform3f(glGetUniformLocation(p_flat, "off"), g & 1 ? 13.0f : -13.0f, 0, z);
                glUniform3f(glGetUniformLocation(p_flat, "scl"), 5, 5, 0.8f);
                glDrawArrays(GL_TRIANGLES, 0, nbox);
            }

            glUseProgram(p_fig);
            glUniformMatrix4fv(glGetUniformLocation(p_fig, "vp"), 1, 0, vp);
            glUniform1f(glGetUniformLocation(p_fig, "t"), t);
            glBindTexture(GL_TEXTURE_2D, t_armour);
            glUniform1i(glGetUniformLocation(p_fig, "tex"), 0);
            glBindVertexArray(vao[0]);
            glDrawArraysInstanced(GL_TRIANGLES, 0, nfig, ninst);

            double t1, t2, t3, cpu = 0;
            if (pass == 0) {
                /* plain: finish, read, copy */
                glFinish();
                t1 = now_ms();
                glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, rbuf);
                t2 = now_ms();
                memcpy(screen, rbuf, bytes);
                t3 = now_ms();
            } else {
                /* pipelined: start this frame's read into one PBO, take the
                 * last frame's from the other */
                glBindBuffer(GL_PIXEL_PACK_BUFFER, pbo[f & 1]);
                glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, 0);
                t1 = now_ms();
                glBindBuffer(GL_PIXEL_PACK_BUFFER, pbo[(f + 1) & 1]);
                double c0 = now_ms();
                void *m = f ? glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, (GLsizeiptr) bytes,
                                               GL_MAP_READ_BIT) : NULL;
                t2 = now_ms();
                if (m) {
                    memcpy(screen, m, bytes);
                    glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
                }
                glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
                t3 = now_ms();
                cpu = (t1 - t0) + (t3 - c0);   /* submit + copy; the map waits */
            }
            if (f < 10)
                continue;                       /* warm up */
            double d[6] = { t1 - t0, t2 - t1, t3 - t2, t3 - t0, t3 - t0, cpu };
            int k0 = pass ? 4 : 0, k1 = pass ? 6 : 4;
            for (int k = k0; k < k1; k++) {
                sum[k] += d[k];
                if (d[k] > worst[k])
                    worst[k] = d[k];
            }
        }

    printf("\n%dx%d, %d figures + 5 giants (%d triangles each), %d gates, %d frames\n",
           W, H, NFIG, nfig / 3, NGATE, NFRAMES);
    printf("  %-28s %8s %8s\n", "", "avg ms", "worst");
    for (int k = 0; k < 6; k++)
        printf("  %-28s %8.2f %8.2f\n", what[k], sum[k] / NFRAMES, worst[k]);
    double plain = sum[3] / NFRAMES, piped = sum[4] / NFRAMES;
    printf("\n  30 fps (33.3 ms): plain %s, pipelined %s\n", plain < 33.3 ? "fits" : "NO",
           piped < 33.3 ? "fits" : "NO");
    printf("  60 fps (16.7 ms): plain %s, pipelined %s\n", plain < 16.7 ? "fits" : "NO",
           piped < 16.7 ? "fits" : "NO");

    const char *dump = getenv("PS3D_DUMP");
    if (dump) {
        FILE *fp = fopen(dump, "wb");
        if (fp) {
            fprintf(fp, "P6\n%d %d\n255\n", W, H);
            for (size_t i = 0; i < (size_t) W * H; i++)
                fwrite(screen + i * 4 + 1, 1, 3, fp);   /* 00 RR GG BB */
            fclose(fp);
            printf("  wrote %s\n", dump);
        }
    }
    return 0;
}
