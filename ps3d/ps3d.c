/*
 * ps3d - Crowd Runner's frames drawn on the Pi's GPU (doc/PS3D.md).
 *
 * A process of its own, started by the emulator (platforms/atari/ps3d/
 * ps3d_client.c) when a program first asks for PS3D, pinned to core 1.
 * It owns a GLES 3 context on the V3D render node (no display), and for
 * each display list the program sends (ps3d_list.h, through the shared
 * memory of ps3d_proto.h) it draws the frame and reads it back in the
 * fVDI 32bpp layout for the emulator to copy into the program's window.
 *
 *   ps3d --shm NAME --fd N --pak FILE     as the emulator starts it
 *   ps3d --test LIST PAK OUT.ppm [N]      draw a saved list N times (timed)
 *
 * The drawing, in order: the sky (a gradient), the horizon (hills,
 * volcanoes...), then with depth the element round the track (water,
 * clouds, earth, lava, below the track's level), the track (road, belts,
 * kerbs), boxes (gates, walls, portal), the castle, figures (instanced,
 * animated in the vertex shader), sprites, text in the world, then the
 * 2D rectangles over it all (the HUD). Haze by distance as the 68k game
 * had it. Then one pass puts the channels in fVDI order (00 RR GG BB) for
 * a plain copy out.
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
#include <errno.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <zlib.h>

#include <gbm.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>

#include "ps3d_list.h"
#include "ps3d_proto.h"

static double now_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static struct ps3d_shm *g_shm;

static void fail(const char *m)
{
	fprintf(stderr, "ps3d: %s\n", m);
	if (g_shm) {
		snprintf(g_shm->error, sizeof g_shm->error, "%s", m);
		__sync_synchronize();
		g_shm->state = PS3D_ST_FAILED;
	}
	exit(1);
}

/* ------------------------------------------------------- GL context ---- */
static void gl_init(void)
{
	const char *node = getenv("PS3D_DRI");
	const char *nodes[] = { node, "/dev/dri/renderD128", "/dev/dri/card0" };
	EGLDisplay dpy;
	int fd = -1;

	for (unsigned i = 0; i < 3 && fd < 0; i++)
		if (nodes[i] && *nodes[i])
			fd = open(nodes[i], O_RDWR | O_CLOEXEC);
	PFNEGLGETPLATFORMDISPLAYEXTPROC getdpy =
		(PFNEGLGETPLATFORMDISPLAYEXTPROC) eglGetProcAddress("eglGetPlatformDisplayEXT");
	if (!getdpy)
		fail("no eglGetPlatformDisplayEXT");
	if (fd >= 0) {
		struct gbm_device *gbm = gbm_create_device(fd);
		if (!gbm)
			fail("gbm_create_device failed");
		dpy = getdpy(EGL_PLATFORM_GBM_KHR, gbm, NULL);
	} else
		dpy = getdpy(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
	EGLint maj, min;
	if (dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, &maj, &min))
		fail("eglInitialize failed");
	if (!eglBindAPI(EGL_OPENGL_ES_API))
		fail("eglBindAPI failed");
	static const EGLint ctx_attr[] = { EGL_CONTEXT_MAJOR_VERSION, 3, EGL_NONE };
	EGLContext ctx = eglCreateContext(dpy, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, ctx_attr);
	if (ctx == EGL_NO_CONTEXT)
		fail("no GLES 3 context");
	if (!eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx))
		fail("eglMakeCurrent failed");
	fprintf(stderr, "ps3d: %s / %s\n", glGetString(GL_RENDERER), glGetString(GL_VERSION));
}

static GLuint shader(GLenum type, const char *src)
{
	GLuint s = glCreateShader(type);
	GLint ok;

	glShaderSource(s, 1, &src, NULL);
	glCompileShader(s);
	glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		char log[2048];
		glGetShaderInfoLog(s, sizeof log, NULL, log);
		fprintf(stderr, "%s\n", log);
		fail("shader compile failed");
	}
	return s;
}

static GLuint program(const char *vs, const char *fs)
{
	GLuint p = glCreateProgram();
	GLint ok;

	glAttachShader(p, shader(GL_VERTEX_SHADER, vs));
	glAttachShader(p, shader(GL_FRAGMENT_SHADER, fs));
	glLinkProgram(p);
	glGetProgramiv(p, GL_LINK_STATUS, &ok);
	if (!ok)
		fail("program link failed");
	return p;
}

/* ------------------------------------------------------------- pack ---- */
static GLuint g_tex[P3T_N];
static GLuint g_dot;              /* a soft round spot: the sparks and bits */
static int g_tw[P3T_N], g_th[P3T_N], g_talpha[P3T_N];
static long g_t;                  /* the game's step: the obstacles' motion, the portal's frames */
static short g_tm[P3T_N][4];             /* the castles' bridge metrics */
static float g_aniso;

static void pak_load(const char *path)
{
	FILE *f = fopen(path, "rb");
	long len;
	unsigned char *d;

	if (!f) {
		char m[200];
		snprintf(m, sizeof m, "cannot open the pack %s", path);
		fail(m);
	}
	fseek(f, 0, SEEK_END);
	len = ftell(f);
	rewind(f);
	d = malloc((size_t) len);
	if (!d || fread(d, 1, (size_t) len, f) != (size_t) len)
		fail("cannot read the pack");
	fclose(f);
	if (len < 12 || memcmp(d, "C3DP", 4) || P3_GET32(d + 4) != 1)
		fail("not a CROWD3D.PAK");
	unsigned n = (unsigned) P3_GET32(d + 8);
	if (strstr((const char *) glGetString(GL_EXTENSIONS), "GL_EXT_texture_filter_anisotropic"))
		g_aniso = 4.0f;
	for (unsigned i = 0; i < n; i++) {
		const unsigned char *e = d + 12 + 28 * i;
		unsigned id = P3_GET16(e), w = P3_GET16(e + 2), h = P3_GET16(e + 4), fl = P3_GET16(e + 6);
		unsigned long off = P3_GET32(e + 16), zb = P3_GET32(e + 20), raw = P3_GET32(e + 24);
		if (id >= P3T_N || off + zb > (unsigned long) len || raw != (unsigned long) w * h * 4)
			continue;
		unsigned char *px = malloc(raw);
		uLongf out = raw;
		if (!px || uncompress(px, &out, d + off, zb) != Z_OK || out != raw) {
			free(px);
			continue;
		}
		for (int k = 0; k < 4; k++)
			g_tm[id][k] = (short) P3_GET16(e + 8 + 2 * k);
		glGenTextures(1, &g_tex[id]);
		glBindTexture(GL_TEXTURE_2D, g_tex[id]);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, (GLsizei) w, (GLsizei) h, 0, GL_RGBA,
		             GL_UNSIGNED_BYTE, px);
		glGenerateMipmap(GL_TEXTURE_2D);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, fl & 2 ? GL_REPEAT : GL_CLAMP_TO_EDGE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, fl & 2 ? GL_REPEAT : GL_CLAMP_TO_EDGE);
		if (g_aniso > 0 && (fl & 2))
			glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MAX_ANISOTROPY_EXT, g_aniso);
		g_tw[id] = (int) w;
		g_th[id] = (int) h;
		g_talpha[id] = fl & 1;
		free(px);
	}
	free(d);
	/* anything missing draws as plain white, tinted */
	if (!g_tex[P3T_NONE]) {
		static const unsigned char white[4] = { 255, 255, 255, 255 };
		glGenTextures(1, &g_tex[P3T_NONE]);
		glBindTexture(GL_TEXTURE_2D, g_tex[P3T_NONE]);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, white);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	}
	for (int i = 0; i < P3T_N; i++)
		if (!g_tex[i])
			g_tex[i] = g_tex[P3T_NONE];
	/* the sparks and bits: a soft round spot, not a square */
	if (!g_dot) {
		static unsigned char dot[32 * 32 * 4];
		for (int y = 0; y < 32; y++)
			for (int x = 0; x < 32; x++) {
				float dx = ((float) x + 0.5f - 16) / 16, dy = ((float) y + 0.5f - 16) / 16;
				float r = sqrtf(dx * dx + dy * dy), a = r >= 1 ? 0 : (1 - r) * (1 - r) * 1.6f;
				unsigned char *q = dot + 4 * (y * 32 + x);
				q[0] = q[1] = q[2] = 255;
				q[3] = (unsigned char) (a > 1 ? 255 : a * 255);
			}
		glGenTextures(1, &g_dot);
		glBindTexture(GL_TEXTURE_2D, g_dot);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 32, 32, 0, GL_RGBA, GL_UNSIGNED_BYTE, dot);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	}
}

/* ---------------------------------------------------------- shaders ---- */
/*
 * The scene is drawn in plain RGBA, so the painted pictures' soft edges
 * blend; one last pass then writes the channels in fVDI's order (00 RR GG
 * BB) into what is read back.
 */

/* the world: position, uv, colour (rgba), aux.x light (1 = as is),
 * aux.y the haze: 0 full, 1 at most 110/256 (the earth), 2 none */
static const char *VS_W =
	"#version 300 es\n"
	"layout(location=0) in vec3 p; layout(location=1) in vec2 uv;\n"
	"layout(location=2) in vec4 c; layout(location=3) in vec2 aux;\n"
	"uniform mat4 M; uniform float camz;\n"
	"out vec2 v_uv; out vec4 v_c; out float v_d; out float v_fm;\n"
	"void main() { gl_Position = M * vec4(p, 1.0); v_uv = uv;\n"
	"  v_c = vec4(c.rgb * aux.x, c.a); v_d = p.z - camz; v_fm = aux.y; }\n";

/* the haze: a colour, or - under a panorama with its own sky - the
 * panorama's foot straight above, blurred, so the far ground fades into
 * the painting column by column (pr: its left edge, width, mirrored
 * copies, on; screen pixels) */
#define FOG_FN \
	"uniform vec3 haze; uniform float fogz;\n" \
	"uniform sampler2D pano; uniform highp vec4 pr, pr2;\n" \
	"vec3 haze_at() {\n" \
	"  highp float u = (gl_FragCoord.x - pr.x) / pr.y;\n" \
	"  if (pr.z > 0.5) { highp float k = floor(u); u -= k; if (mod(k, 2.0) > 0.5) u = 1.0 - u; }\n" \
	"  highp float y = gl_FragCoord.y, v = clamp((y - pr2.x) / pr2.y, 0.0, 0.995);\n" \
	"  return textureLod(pano, vec2(clamp(u, 0.0, 1.0), v), clamp(1.0 + (y - pr2.z) / 2.5, 0.0, 5.0)).rgb; }\n" \
	"vec3 fog(vec3 c, float d, float m) {\n" \
	"  if (m > 1.5) return c;\n" \
	"  float f = d * 16.0 / (15.0 * fogz); f = clamp(f * f, 0.0, m > 0.5 ? 0.43 : 1.0);\n" \
	"  if (pr.w > 0.5) {\n" \
	"    /* under a panorama with its own sky: the far ground melts into\n" \
	"     * the painting over the rows just under its foot (and is the\n" \
	"     * painting itself above that), not into a flat haze */\n" \
	"    float r = clamp(1.0 - (gl_FragCoord.y - pr2.z) / 20.0, 0.0, 1.0);\n" \
	"    /* only the far ground: a giant's head above the horizon line is\n" \
	"     * nearer than the haze and must stay in front of the painting */\n" \
	"    r *= clamp((d - fogz) / fogz, 0.0, 1.0);\n" \
	"    f = max(min(f, 0.55), r * r * (3.0 - 2.0 * r));\n" \
	"    return f < 0.004 ? c : mix(c, haze_at(), f); }\n" \
	"  if (f < 0.004) return c;\n" \
	"  return mix(c, haze, f); }\n"

static const char *FS_W =
	"#version 300 es\n"
	"precision mediump float;\n"
	"in vec2 v_uv; in vec4 v_c; in float v_d; in float v_fm;\n"
	"uniform sampler2D tex; uniform float atest; uniform float premul;\n"
	FOG_FN
	"out vec4 o;\n"
	"void main() { vec4 t = texture(tex, v_uv) * v_c;\n"
	"  if (t.a < atest) discard;\n"
	"  vec3 c = fog(t.rgb, v_d, v_fm); if (premul > 0.5) c *= t.a;\n"
	"  o = vec4(c, t.a); }\n";

/* figures: one instanced box model, limbs swung in the shader */
static const char *VS_F =
	"#version 300 es\n"
	"layout(location=0) in vec3 p; layout(location=1) in vec3 nrm;\n"
	"layout(location=2) in float bone;\n"
	"layout(location=3) in vec4 i0;   /* x y z scale */\n"
	"layout(location=4) in vec4 i1;   /* phase(0..1) facing(rad) anim param(0..1) */\n"
	"layout(location=5) in vec4 i2;   /* tint rgb, flash */\n"
	"layout(location=6) in vec4 i3;   /* squash, widen, -, - */\n"
	"uniform mat4 M; uniform float camz;\n"
	"out vec3 v_c; out float v_d;\n"
	"vec3 rx(vec3 q, float a) { float c = cos(a), s = sin(a);\n"
	"  return vec3(q.x, c * q.y - s * q.z, s * q.y + c * q.z); }\n"
	"void main() {\n"
	"  float ph = i1.x * 6.2831853, anim = i1.z, par = i1.w;\n"
	"  float sw = 0.0, arm = 0.0, bob = 0.0, legL = 0.0, legR = 0.0;\n"
	"  if (anim == 1.0 || anim == 2.0) {                /* walk, run */\n"
	"    sw = sin(ph) * (anim == 2.0 ? 0.85 : 0.55); bob = abs(sin(ph)) * (anim == 2.0 ? 0.12 : 0.06);\n"
	"    legL = sw; legR = -sw; arm = -sw;\n"
	"  } else if (anim == 3.0) {                         /* stomp: the left boot up */\n"
	"    legL = -par * 1.3; legR = 0.0; arm = 0.0;\n"
	"  }\n"
	"  vec3 q = p * vec3(i3.y, 1.0, i3.y); vec3 n = nrm;\n"
	"  if (bone >= 3.0) {                                /* legs from the hip */\n"
	"    float a = bone == 3.0 ? legL : legR;\n"
	"    q.y -= 0.9; q = rx(q, a); q.y += 0.9; n = rx(n, a);\n"
	"  } else if (bone >= 1.0) {                         /* arms from the shoulder */\n"
	"    float a = anim == 0.0 ? -1.45 : (bone == 1.0 ? arm : -arm);\n"
	"    q.y -= 1.75; q = rx(q, a); q.y += 1.75; n = rx(n, a);\n"
	"  }\n"
	"  q.y += bob;\n"
	"  if (anim == 4.0) {                                /* falling back */\n"
	"    float a = -min(par * 2.4, 1.5); q = rx(q, a); n = rx(n, a); q.y -= par * 0.6; }\n"
	"  q.y *= i3.x;\n"
	"  float c = cos(i1.y), s = sin(i1.y);\n"
	"  q = vec3(c * q.x + s * q.z, q.y, -s * q.x + c * q.z);\n"
	"  n = vec3(c * n.x + s * n.z, n.y, -s * n.x + c * n.z);\n"
	"  vec3 w = q * i0.w + i0.xyz;\n"
	"  gl_Position = M * vec4(w, 1.0); v_d = w.z - camz;\n"
	"  float l = 0.42 + 0.58 * max(dot(n, normalize(vec3(-0.4, 0.8, -0.45))), 0.0);\n"
	"  v_c = mix(i2.rgb * l, vec3(1.0), i2.a);\n"
	"}\n";

static const char *FS_F =
	"#version 300 es\n"
	"precision mediump float;\n"
	"in vec3 v_c; in float v_d;\n"
	FOG_FN
	"out vec4 o;\n"
	"void main() { o = vec4(fog(v_c, v_d, 0.0), 1.0); }\n";

/* 2D: pixels, top-left origin */
static const char *VS_2 =
	"#version 300 es\n"
	"layout(location=0) in vec3 p; layout(location=1) in vec2 uv;\n"
	"layout(location=2) in vec4 c;\n"
	"uniform vec2 scr;\n"
	"out vec2 v_uv; out vec4 v_c;\n"
	"void main() { gl_Position = vec4(p.x * 2.0 / scr.x - 1.0, p.y * 2.0 / scr.y - 1.0, 0.0, 1.0);\n"
	"  v_uv = uv; v_c = c; }\n";
static const char *FS_2 =
	"#version 300 es\n"
	"precision mediump float;\n"
	"in vec2 v_uv; in vec4 v_c; uniform sampler2D tex; uniform float atest, lodf; out vec4 o;\n"
	"void main() { vec4 c = (lodf < 0.0 ? texture(tex, v_uv) : textureLod(tex, v_uv, lodf)) * v_c;\n"
	"  if (c.a < atest) discard;\n"
	"  o = c; }\n";

/* the last pass: channels to fVDI's 00 RR GG BB */
static const char *VS_Q =
	"#version 300 es\n"
	"layout(location=0) in vec2 p; out vec2 v;\n"
	"void main() { gl_Position = vec4(p, 0.0, 1.0); v = p * 0.5 + 0.5; }\n";
static const char *FS_Q =
	"#version 300 es\n"
	"precision mediump float; in vec2 v; uniform sampler2D tex; out vec4 o;\n"
	"void main() { vec3 c = texture(tex, v).rgb; o = vec4(0.0, c.r, c.g, c.b); }\n";

static GLuint p_w, p_f, p_2, p_q;

/* this frame's panorama, for the haze (FOG_FN's pr) */
static float g_pr[4], g_pr2[4];
static int g_pano_tex;

static void fog_uniforms(GLuint prog)
{
	glUniform4f(glGetUniformLocation(prog, "pr"), g_pr[0], g_pr[1], g_pr[2], g_pr[3]);
	glUniform4f(glGetUniformLocation(prog, "pr2"), g_pr2[0], g_pr2[1], g_pr2[2], g_pr2[3]);
	glUniform1i(glGetUniformLocation(prog, "pano"), 1);
	glActiveTexture(GL_TEXTURE1);
	glBindTexture(GL_TEXTURE_2D, g_tex[g_pano_tex]);
	glActiveTexture(GL_TEXTURE0);
}

/* ---------------------------------------------------------- batches ---- */
typedef struct { float p[3], uv[2], c[4], aux[2]; } WV;

typedef struct {
	WV *v;
	int n, cap;
} BATCH;

static BATCH b_world[P3T_N];      /* opaque, or cut out by alpha */
static BATCH b_add[P3T_N];        /* added: glows */
static BATCH b_2d;                /* the HUD: rectangles */

static WV *bat_add(BATCH *b, int n)
{
	if (b->n + n > b->cap) {
		b->cap = (b->n + n) * 2 + 256;
		b->v = realloc(b->v, sizeof(WV) * (size_t) b->cap);
		if (!b->v)
			fail("out of memory");
	}
	b->n += n;
	return b->v + b->n - n;
}

static void rgbf(unsigned long rgb, float a, float *c)
{
	c[0] = (float) ((rgb >> 16) & 255) / 255.0f;
	c[1] = (float) ((rgb >> 8) & 255) / 255.0f;
	c[2] = (float) (rgb & 255) / 255.0f;
	c[3] = a;
}

/* a quad (two triangles), corners in order round it */
static void quad(BATCH *b, const float P[4][3], const float UV[4][2], unsigned long rgb, float a,
                 float light, float fogm)
{
	static const int o[6] = { 0, 1, 2, 0, 2, 3 };
	WV *v = bat_add(b, 6);
	float c[4];

	rgbf(rgb, a, c);
	for (int i = 0; i < 6; i++) {
		memcpy(v[i].p, P[o[i]], sizeof v[i].p);
		memcpy(v[i].uv, UV[o[i]], sizeof v[i].uv);
		memcpy(v[i].c, c, sizeof c);
		v[i].aux[0] = light;
		v[i].aux[1] = fogm;
	}
}

/* a flat rectangle on the ground (y), x0..x1, z0..z1, uv = (x, z) / (us, vs)
 * shifted by (uo, vo) */
static void ground(int tex, float y, float x0, float x1, float z0, float z1, float us, float vs,
                   float uo, float vo, unsigned long rgb, float fogm)
{
	if (x1 <= x0 || z1 <= z0)
		return;
	const float P[4][3] = { { x0, y, z0 }, { x1, y, z0 }, { x1, y, z1 }, { x0, y, z1 } };
	/* v runs down the texture as z comes towards us */
	const float UV[4][2] = { { (x0 - uo) / us, (z0 - vo) / vs }, { (x1 - uo) / us, (z0 - vo) / vs },
	                         { (x1 - uo) / us, (z1 - vo) / vs }, { (x0 - uo) / us, (z1 - vo) / vs } };
	quad(&b_world[tex], P, UV, rgb, 1.0f, 1.0f, fogm);
}

/* ------------------------------------------------------------- font ---- */
/* the game's own 5 x 7 font (crowd.c) */
static const unsigned char font_digits[10][7] = {
	{0x0E,0x11,0x13,0x15,0x19,0x11,0x0E}, {0x04,0x0C,0x04,0x04,0x04,0x04,0x0E},
	{0x0E,0x11,0x01,0x02,0x04,0x08,0x1F}, {0x1F,0x02,0x04,0x02,0x01,0x11,0x0E},
	{0x02,0x06,0x0A,0x12,0x1F,0x02,0x02}, {0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E},
	{0x06,0x08,0x10,0x1E,0x11,0x11,0x0E}, {0x1F,0x01,0x02,0x04,0x08,0x08,0x08},
	{0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E}, {0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C} };
static const unsigned char g_plus[7]  = {0x00,0x04,0x04,0x1F,0x04,0x04,0x00};
static const unsigned char g_minus[7] = {0x00,0x00,0x00,0x1F,0x00,0x00,0x00};
static const unsigned char g_times[7] = {0x00,0x11,0x0A,0x04,0x0A,0x11,0x00};
static const unsigned char g_slash[7] = {0x01,0x01,0x02,0x04,0x08,0x10,0x10};

static const unsigned char *glyph(char ch)
{
	if (ch >= '0' && ch <= '9') return font_digits[ch - '0'];
	switch (ch) {
	case '+': return g_plus;
	case '-': return g_minus;
	case '*': return g_times;
	case '/': return g_slash;
	}
	return NULL;
}

/* text standing at z, centred on x, its foot at y, h tall */
static void text3d(const char *s, int n, float x, float y, float z, float h, unsigned long col,
                   unsigned long outline)
{
	float px = h / 7.0f, w = (float) (n * 6 - 1) * px;
	static const float UV[4][2] = { {0, 0}, {0, 0}, {0, 0}, {0, 0} };

	for (int pass = 0; pass < 2; pass++) {
		float off = pass ? 0 : px * 0.45f, dz = pass ? -4.0f : -2.0f;
		for (int i = 0; i < n; i++) {
			const unsigned char *g = glyph(s[i]);
			if (!g)
				continue;
			for (int r = 0; r < 7; r++)
				for (int c = 0; c < 5; c++) {
					if (!(g[r] & (0x10 >> c)))
						continue;
					float x0 = x - w / 2 + ((float) (i * 6 + c)) * px + off;
					float y1 = y + h - (float) r * px - off;
					const float P[4][3] = { { x0, y1 - px, z + dz }, { x0 + px, y1 - px, z + dz },
					                        { x0 + px, y1, z + dz }, { x0, y1, z + dz } };
					quad(&b_world[P3T_NONE], P, UV, pass ? col : outline, 1.0f, 1.0f, 0.0f);
				}
		}
	}
}

/* ----------------------------------------------------------- models ---- */
typedef struct { float p[3], n[3], bone; } FV;

static int add_box(FV *v, float x0, float y0, float z0, float x1, float y1, float z1, float bone)
{
	static const int f[6][4] = { {0,1,3,2}, {4,6,7,5}, {0,4,5,1}, {2,3,7,6}, {0,2,6,4}, {1,5,7,3} };
	static const float nn[6][3] = { {-1,0,0}, {1,0,0}, {0,-1,0}, {0,1,0}, {0,0,-1}, {0,0,1} };
	static const int tri[6] = { 0, 1, 2, 0, 2, 3 };
	int k = 0;

	for (int s = 0; s < 6; s++)
		for (int t = 0; t < 6; t++) {
			int i = f[s][tri[t]];
			FV *q = &v[k++];
			q->p[0] = i & 4 ? x1 : x0;
			q->p[1] = i & 2 ? y1 : y0;
			q->p[2] = i & 1 ? z1 : z0;
			memcpy(q->n, nn[s], sizeof q->n);
			q->bone = bone;
		}
	return k;
}

/* the placeholder figure: 2.35 tall, front +z; bones 0 body, 1/2 arms, 3/4 legs */
static int figure(FV *v)
{
	int n = 0;
	n += add_box(v + n, -0.35f, 1.0f, -0.2f, 0.35f, 1.8f, 0.2f, 0);
	n += add_box(v + n, -0.2f, 1.85f, -0.2f, 0.2f, 2.25f, 0.2f, 0);
	n += add_box(v + n, -0.25f, 2.2f, -0.25f, 0.25f, 2.35f, 0.25f, 0);
	n += add_box(v + n, -0.38f, 0.85f, -0.22f, 0.38f, 1.0f, 0.22f, 0);
	n += add_box(v + n, -0.6f, 1.0f, -0.12f, -0.4f, 1.75f, 0.12f, 1);
	n += add_box(v + n, 0.4f, 1.0f, -0.12f, 0.6f, 1.75f, 0.12f, 2);
	n += add_box(v + n, -0.3f, 0.0f, -0.14f, -0.05f, 0.9f, 0.14f, 3);
	n += add_box(v + n, 0.05f, 0.0f, -0.14f, 0.3f, 0.9f, 0.14f, 4);
	n += add_box(v + n, -0.32f, 0.0f, -0.05f, -0.03f, 0.12f, 0.3f, 3);
	n += add_box(v + n, 0.03f, 0.0f, -0.05f, 0.32f, 0.12f, 0.3f, 4);
	return n;
}

static GLuint vao_fig, vbo_fig, vbo_inst, vao_w, vbo_w, vao_q, vbo_q, vao_s, vbo_s;
static int n_fig;
static float *g_inst;
static int g_ninst, g_capinst;

static void inst_add(float x, float y, float z, float scale, float phase, float facing, float anim,
                     float param, unsigned long tint, float flash, float squash, float widen)
{
	if (g_ninst >= g_capinst) {
		g_capinst = g_capinst * 2 + 256;
		g_inst = realloc(g_inst, sizeof(float) * 16 * (size_t) g_capinst);
		if (!g_inst)
			fail("out of memory");
	}
	float *q = g_inst + 16 * g_ninst++;
	q[0] = x; q[1] = y; q[2] = z; q[3] = scale;
	q[4] = phase; q[5] = facing; q[6] = anim; q[7] = param;
	rgbf(tint, flash, q + 8);
	q[12] = squash; q[13] = widen; q[14] = 0; q[15] = 0;
}

static void gl_objects(void)
{
	static FV fig[400];

	p_w = program(VS_W, FS_W);
	p_f = program(VS_F, FS_F);
	p_2 = program(VS_2, FS_2);
	p_q = program(VS_Q, FS_Q);

	n_fig = figure(fig);
	glGenVertexArrays(1, &vao_fig);
	glBindVertexArray(vao_fig);
	glGenBuffers(1, &vbo_fig);
	glBindBuffer(GL_ARRAY_BUFFER, vbo_fig);
	glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr) (n_fig * sizeof(FV)), fig, GL_STATIC_DRAW);
	glEnableVertexAttribArray(0);
	glVertexAttribPointer(0, 3, GL_FLOAT, 0, sizeof(FV), (void *) 0);
	glEnableVertexAttribArray(1);
	glVertexAttribPointer(1, 3, GL_FLOAT, 0, sizeof(FV), (void *) 12);
	glEnableVertexAttribArray(2);
	glVertexAttribPointer(2, 1, GL_FLOAT, 0, sizeof(FV), (void *) 24);
	glGenBuffers(1, &vbo_inst);
	glBindBuffer(GL_ARRAY_BUFFER, vbo_inst);
	for (int a = 0; a < 4; a++) {
		glEnableVertexAttribArray(3 + a);
		glVertexAttribPointer(3 + a, 4, GL_FLOAT, 0, 64, (void *) (intptr_t) (16 * a));
		glVertexAttribDivisor(3 + a, 1);
	}

	glGenVertexArrays(1, &vao_w);
	glBindVertexArray(vao_w);
	glGenBuffers(1, &vbo_w);
	glBindBuffer(GL_ARRAY_BUFFER, vbo_w);
	glEnableVertexAttribArray(0);
	glVertexAttribPointer(0, 3, GL_FLOAT, 0, sizeof(WV), (void *) 0);
	glEnableVertexAttribArray(1);
	glVertexAttribPointer(1, 2, GL_FLOAT, 0, sizeof(WV), (void *) 12);
	glEnableVertexAttribArray(2);
	glVertexAttribPointer(2, 4, GL_FLOAT, 0, sizeof(WV), (void *) 20);
	glEnableVertexAttribArray(3);
	glVertexAttribPointer(3, 2, GL_FLOAT, 0, sizeof(WV), (void *) 36);

	/* the sprites: the same layout, a buffer of their own */
	glGenVertexArrays(1, &vao_s);
	glBindVertexArray(vao_s);
	glGenBuffers(1, &vbo_s);
	glBindBuffer(GL_ARRAY_BUFFER, vbo_s);
	glEnableVertexAttribArray(0);
	glVertexAttribPointer(0, 3, GL_FLOAT, 0, sizeof(WV), (void *) 0);
	glEnableVertexAttribArray(1);
	glVertexAttribPointer(1, 2, GL_FLOAT, 0, sizeof(WV), (void *) 12);
	glEnableVertexAttribArray(2);
	glVertexAttribPointer(2, 4, GL_FLOAT, 0, sizeof(WV), (void *) 20);
	glEnableVertexAttribArray(3);
	glVertexAttribPointer(3, 2, GL_FLOAT, 0, sizeof(WV), (void *) 36);

	static const float q[12] = { -1, -1, 1, -1, 1, 1, -1, -1, 1, 1, -1, 1 };
	glGenVertexArrays(1, &vao_q);
	glBindVertexArray(vao_q);
	glGenBuffers(1, &vbo_q);
	glBindBuffer(GL_ARRAY_BUFFER, vbo_q);
	glBufferData(GL_ARRAY_BUFFER, sizeof q, q, GL_STATIC_DRAW);
	glEnableVertexAttribArray(0);
	glVertexAttribPointer(0, 2, GL_FLOAT, 0, 8, (void *) 0);
}

/* ------------------------------------------------------ framebuffers ---- */
static GLuint fbo_s, rb_s, tex_s, fbo_o, rb_o;
static int fb_w, fb_h;

static void fb_size(int w, int h)
{
	if (w == fb_w && h == fb_h)
		return;
	if (fb_w) {
		glDeleteFramebuffers(1, &fbo_s);
		glDeleteRenderbuffers(1, &rb_s);
		glDeleteTextures(1, &tex_s);
		glDeleteFramebuffers(1, &fbo_o);
		glDeleteRenderbuffers(1, &rb_o);
	}
	/* the scene: colour as a texture (the last pass reads it) + depth */
	glGenFramebuffers(1, &fbo_s);
	glBindFramebuffer(GL_FRAMEBUFFER, fbo_s);
	glGenTextures(1, &tex_s);
	glBindTexture(GL_TEXTURE_2D, tex_s);
	glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, w, h);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex_s, 0);
	glGenRenderbuffers(1, &rb_s);
	glBindRenderbuffer(GL_RENDERBUFFER, rb_s);
	glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, w, h);
	glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, rb_s);
	if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
		fail("scene framebuffer incomplete");
	/* what is read back */
	glGenFramebuffers(1, &fbo_o);
	glBindFramebuffer(GL_FRAMEBUFFER, fbo_o);
	glGenRenderbuffers(1, &rb_o);
	glBindRenderbuffer(GL_RENDERBUFFER, rb_o);
	glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, w, h);
	glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb_o);
	if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
		fail("output framebuffer incomplete");
	fb_w = w;
	fb_h = h;
}

/* -------------------------------------------------------------- draw ---- */
typedef struct {
	float camx, camy, camz, f, cx, hor, znear, zfar;
	int w, h;
	int element;
	unsigned long sky, haze, voidc;
	long t, dist, dist_l, dist_r;
	float tw, gw, seam, slab, rail, endz, fogz;
	int have_cam, have_scene;
} VIEW;

static int32_t s32(const unsigned char *p) { return (int32_t) P3_GET32(p); }
static int16_t s16(const unsigned char *p) { return (int16_t) P3_GET16(p); }

/* the projection the 68k game used, as a matrix: x across, y up, z away;
 * screen rows top first (so the read-back is in screen order) */
static void matrix(const VIEW *v, float *m)
{
	float a = 2 * v->f / (float) v->w, b = 2 * v->cx / (float) v->w - 1;
	float c = 2 * v->f / (float) v->h, e = 1 - 2 * v->hor / (float) v->h;
	float n = v->znear, F = v->zfar;
	float A = (F + n) / (F - n), B = -2 * F * n / (F - n);

	memset(m, 0, 16 * sizeof *m);
	m[0] = a;   m[8] = b;   m[12] = -a * v->camx - b * v->camz;
	m[5] = -c;  m[9] = -e;  m[13] = c * v->camy + e * v->camz;
	m[10] = A;  m[14] = -A * v->camz + B;
	m[11] = 1;  m[15] = -v->camz;
}

/* ------------------------------------------------- painted pictures ---- */
static int g_el;                  /* this frame's element */

static int have(int t)
{
	return t > 0 && t < P3T_N && g_tex[t] != g_tex[P3T_NONE];
}

static int el(int part)
{
	return P3T_EL + (g_el & 3) * P3E_N + part;
}

/* the cut-out pictures standing in the world - figures, arrows, the
 * gates' numbers - drawn far to near after everything solid, so their
 * soft edges blend over what is behind them */
typedef struct {
	int tex;
	float u0, u1, x, y, z, w, h;
	unsigned long tint;
	float a, bright;
	int flat;                 /* lying on the ground: w across, h deep */
} SPR;

static SPR *g_spr;
static int g_nspr, g_capspr;
static BATCH b_spr;
static int run_tex[4096], run_at[4096], n_run;

static void spr_add(int tex, int frame, float x, float y, float z, float w, float h,
                    unsigned long tint, float a, float bright)
{
	int frames = g_tm[tex][3] > 0 ? g_tm[tex][3] : 1;

	if (g_nspr >= g_capspr) {
		g_capspr = g_capspr * 2 + 256;
		g_spr = realloc(g_spr, sizeof(SPR) * (size_t) g_capspr);
		if (!g_spr)
			fail("out of memory");
	}
	SPR *s = &g_spr[g_nspr++];
	frame %= frames;
	if (frame < 0)
		frame += frames;
	s->tex = tex;
	s->u0 = (float) frame / (float) frames;
	s->u1 = (float) (frame + 1) / (float) frames;
	s->x = x; s->y = y; s->z = z; s->w = w; s->h = h;
	s->tint = tint;
	s->a = a;
	s->bright = bright;
	s->flat = 0;
}

/* a sheet frame's width for its height */
static float spr_w(int tex, float h)
{
	int frames = g_tm[tex][3] > 0 ? g_tm[tex][3] : 1;
	return h * ((float) g_tw[tex] / (float) frames) / (float) g_th[tex];
}

static int spr_far_first(const void *a, const void *b)
{
	float za = ((const SPR *) a)->z, zb = ((const SPR *) b)->z;
	return za < zb ? 1 : za > zb ? -1 : 0;
}

static void spr_build(void)
{
	b_spr.n = 0;
	n_run = 0;
	qsort(g_spr, (size_t) g_nspr, sizeof(SPR), spr_far_first);
	for (int i = 0; i < g_nspr; i++) {
		SPR *s = &g_spr[i];
		const float P[4][3] = { { s->x - s->w / 2, s->y, s->z }, { s->x + s->w / 2, s->y, s->z },
		                        { s->x + s->w / 2, s->y + s->h, s->z }, { s->x - s->w / 2, s->y + s->h, s->z } };
		const float F[4][3] = { { s->x - s->w / 2, s->y, s->z - s->h / 2 }, { s->x + s->w / 2, s->y, s->z - s->h / 2 },
		                        { s->x + s->w / 2, s->y, s->z + s->h / 2 }, { s->x - s->w / 2, s->y, s->z + s->h / 2 } };
		const float UV[4][2] = { { s->u0, 1 }, { s->u1, 1 }, { s->u1, 0 }, { s->u0, 0 } };
		if ((!n_run || run_tex[n_run - 1] != s->tex) && n_run < 4096) {
			run_tex[n_run] = s->tex;
			run_at[n_run++] = b_spr.n;
		}
		quad(&b_spr, s->flat ? F : P, UV, s->tint, s->a, s->bright, 0);
	}
}

/* a figure as its painted sheet, if this element has one: 1 if drawn */
static float g_aimx;              /* the x the squad shoots towards */

static int fig_sprite(int model, int anim, float x, float y, float z, float h, int phase,
                      float par, unsigned long tint, float flash, float squash, long t, int look)
{
	int tex = 0, frame = 0, mirror = 0;
	float k = 1.0f;

	(void) tint;
	(void) t;
	if (model == P3M_SOLDIER && look >= 1 && look <= 3 && have(P3T_KN_WALK + (look - 1) * 3)) {
		/* a tier (knight, champion, hero): its own walk, shoot and cheer;
		 * the shoot's frames: stand, nock, draw, full draw, loose, follow
		 * through - param counts down from the shot (3 .. 1) */
		int base = P3T_KN_WALK + (look - 1) * 3;
		if (anim == P3A_CHEER && have(base + 2)) {
			tex = base + 2;
			frame = phase * 6 / 256;
		} else if (anim != P3A_STAND || !have(base + 1)) {
			tex = base;
			frame = phase * 8 / 256;
		} else {
			int shot = (int) (par * 256.0f + 0.5f);
			tex = base + 1;
			frame = shot >= 3 ? 3 : shot == 2 ? 4 : shot == 1 ? 5 : 0;
			mirror = shot > 0 && g_aimx > x + 20;
		}
		k = 1.55f;
		if (g_tm[tex][0] > 0)
			k *= (float) g_tm[tex][0] / 1000.0f;	/* its cell against the walk's */
	} else if (model == P3M_SOLDIER) {
		if (anim == P3A_CHEER && have(P3T_SQ_SHOOT)) {
			tex = P3T_SQ_SHOOT;	/* the archer cheers bow up (the game hops it) */
			frame = 1;
		} else
		if (anim != P3A_STAND && have(P3T_SQ_WALK)) {
			tex = P3T_SQ_WALK;
			frame = phase * 8 / 256;
		} else if (have(P3T_SQ_SHOOT)) {
			/* facing up the track at rest, the bow down (the sheet's last
			 * frame); the draw and the loose only as it shoots (param: 3
			 * steps from its shot - the game's flash) - the sheet draws
			 * those to the left: turned round for an enemy to the right */
			int shot = (int) (par * 256.0f + 0.5f);
			tex = P3T_SQ_SHOOT;
			frame = shot >= 3 ? 1 : shot > 0 ? 2 : 3;
			mirror = shot > 0 && g_aimx > x + 20;
		}
		k = 1.55f;
	} else if (model == P3M_KNIGHT) {
		if (have(el(P3E_ENEMY))) {
			tex = el(P3E_ENEMY);
			frame = phase * 8 / 256;
		}
		k = 1.2f;
	} else if (model == P3M_GIANT) {
		if (anim == P3A_FALL && have(el(P3E_GFALL))) {
			tex = el(P3E_GFALL);
			frame = par >= 0.75f ? 3 : (int) (par * 4);
		} else if (anim == P3A_STOMP && have(el(P3E_GSTOMP))) {
			tex = el(P3E_GSTOMP);
			frame = par > 0.6f ? 1 : par > 0.15f ? 2 : 0;
		} else if (have(el(P3E_GWALK))) {
			tex = el(P3E_GWALK);
			frame = phase * 4 / 256;
		}
		k = 1.1f;
	}
	if (!tex)
		return 0;
	float sh = h * k * squash;
	spr_add(tex, frame, x, y, z, spr_w(tex, sh), sh, 0xFFFFFF, 1.0f, 1.0f + flash * 1.5f);
	if (mirror) {
		SPR *sp = &g_spr[g_nspr - 1];
		float u = sp->u0;
		sp->u0 = sp->u1;
		sp->u1 = u;
	}
	return 1;
}

/* the boxes standing in the world this frame (their faces, as screen
 * rectangles), so a number half hidden behind a nearer gate can be left
 * out rather than show as a stray piece */
typedef struct { float x0, y0, x1, y1, z; } SRECT;
static SRECT g_occ[1024];
static int g_nocc;
static const unsigned char *g_txt[1024];
static int g_ntxt;

static int to_screen(const VIEW *v, float x0, float y0, float x1, float y1, float z, SRECT *o)
{
	float d = z - v->camz;
	if (d < v->znear)
		return 0;
	o->x0 = v->cx + v->f * (x0 - v->camx) / d;
	o->x1 = v->cx + v->f * (x1 - v->camx) / d;
	o->y0 = v->hor - v->f * (y1 - v->camy) / d;
	o->y1 = v->hor - v->f * (y0 - v->camy) / d;
	o->z = z;
	return 1;
}

/* how much of a number shows: 1 clear, 0 mostly behind something nearer */
static float text_shows(const SRECT *t)
{
	float area = (t->x1 - t->x0) * (t->y1 - t->y0), cov = 0;
	if (area <= 0)
		return 1;
	for (int i = 0; i < g_nocc; i++) {
		const SRECT *o = &g_occ[i];
		if (o->z >= t->z - 1)
			continue;
		float w = fminf(t->x1, o->x1) - fmaxf(t->x0, o->x0), h = fminf(t->y1, o->y1) - fmaxf(t->y0, o->y0);
		if (w > 0 && h > 0)
			cov += w * h / area;
	}
	cov = 1.0f - (cov - 0.04f) * 5.0f;
	return cov < 0 ? 0 : cov > 1 ? 1 : cov;
}

/* the gates' numbers in the painted font, centred on x, foot at y */
static int text_font(const VIEW *v, const char *s, int n, float x, float y, float z, float h)
{
	if (!have(P3T_FONT))
		return 0;
	float cell = h * 1.3f, adv = cell * 0.62f, w = adv * (float) n;
	SRECT r;
	float a = 1;
	if (to_screen(v, x - w / 2, y - (cell - h) / 2, x + w / 2, y - (cell - h) / 2 + cell, z - 3, &r))
		a = text_shows(&r);
	if (a <= 0.01f)
		return 1;
	for (int i = 0; i < n; i++) {
		char c = s[i];
		int f = c >= '0' && c <= '9' ? c - '0' : c == '+' ? 10 : c == '-' ? 11 :
		        c == '*' || c == 'x' || c == 'X' ? 12 : c == '/' ? 13 : -1;
		if (f < 0)
			continue;
		spr_add(P3T_FONT, f, x - w / 2 + adv * ((float) i + 0.5f), y - (cell - h) / 2, z - 3,
		        cell, cell, 0xFFFFFF, a, 1.0f);
	}
	return 1;
}

/* a scene's own balustrade, stood up as stone rather than a flat picture:
 * the rail a slab with a front, a back (seen through its openings) and a
 * top; the posts blocks standing out of it, their faces towards the
 * squad carved, their tops capped. The picture is one bay, from the middle
 * of a post to the middle of the next; its metrics (mk3d) say how wide the
 * post is and where the rail's and the posts' tops are */
static void build_balus(const VIEW *v, int id, int side, float zn, float zf)
{
	/* its height: the castle bridge's own (per-mille of the track's width,
	 * from mk3d), else 60 */
	const float y0 = 6;
	float bh = g_tm[id][3] > 2 ? (float) g_tm[id][3] * 2.0f * (v->tw + v->slab) / 1000.0f : 60.0f;
	float L = bh * (float) g_tw[id] / (float) g_th[id];
	float pu = (float) g_tm[id][0] / 1000.0f;               /* post half width, of a bay */
	float vr = (float) g_tm[id][1] / 1000.0f, vp = (float) g_tm[id][2] / 1000.0f;
	float s = side ? 1.0f : -1.0f;                          /* outwards */
	float dir = side ? -1.0f : 1.0f;                        /* reads left to right from the track */
	float pz = pu * L;                                      /* the post's half width along the track */
	float hp = fminf(pz, v->slab * 0.9f), hr = hp * 0.45f;  /* half depths: post, rail */
	/* the posts' outer faces flush with the kerb's: where the castle's
	 * bridge begins, its posts' outer faces are its painted width */
	float bx = s * (v->tw + v->slab - hp);
	float yr = y0 + bh * (1.0f - vr), yp = y0 + bh * (1.0f - vp);
	BATCH *b = &b_world[id];

	/* the rail: its back, its front, its top */
	for (int f = 0; f < 2; f++) {
		float x = bx + (f ? -s * hr : s * hr);
		const float P[4][3] = { { x, y0, zn }, { x, y0, zf }, { x, y0 + bh, zf }, { x, y0 + bh, zn } };
		const float U[4][2] = { { dir * zn / L, 1 }, { dir * zf / L, 1 }, { dir * zf / L, 0 },
		                        { dir * zn / L, 0 } };
		quad(b, P, U, f ? 0xFFFFFF : 0x9A9A9A, 1.0f, 1.0f, 0);
	}
	{
		const float P[4][3] = { { bx - s * hr, yr, zn }, { bx - s * hr, yr, zf },
		                        { bx + s * hr, yr, zf }, { bx + s * hr, yr, zn } };
		float v0 = vr + 0.01f, v1 = vr + 0.04f;
		const float U[4][2] = { { dir * zn / L, v0 }, { dir * zf / L, v0 }, { dir * zf / L, v1 },
		                        { dir * zn / L, v1 } };
		quad(b, P, U, 0xE8E8E8, 1.0f, 1.0f, 0);
	}
	/* the posts, one at every bay's end */
	float xi = bx - s * hp, xo = bx + s * hp;
	for (float k = ceilf((zn - pz) / L); k * L - pz < zf; k += 1.0f) {
		float zc = k * L, za = zc - pz, zb = zc + pz;
		float ua = dir * za / L, ub = dir * zb / L;
		/* its face towards the squad, the picture's post brought forward */
		const float F[4][3] = { { xi, y0, za }, { xi, y0, zb }, { xi, y0 + bh, zb }, { xi, y0 + bh, za } };
		const float FU[4][2] = { { ua, 1 }, { ub, 1 }, { ub, 0 }, { ua, 0 } };
		quad(b, F, FU, 0xFFFFFF, 1.0f, 1.0f, 0);
		/* its side towards us: the same carving, a little in shadow */
		const float S[4][3] = { { xi, y0, za }, { xo, y0, za }, { xo, yp, za }, { xi, yp, za } };
		const float SU[4][2] = { { ua, 1 }, { ub, 1 }, { ub, vp }, { ua, vp } };
		quad(b, S, SU, 0xB4B4B4, 1.0f, 1.0f, 0);
		/* its top */
		float t0 = vp + 0.01f, t1 = vp + 0.04f;
		const float T[4][3] = { { xi, yp, za }, { xi, yp, zb }, { xo, yp, zb }, { xo, yp, za } };
		const float TU[4][2] = { { ua, t0 }, { ub, t0 }, { ub, t1 }, { ua, t1 } };
		quad(b, T, TU, 0xF0F0F0, 1.0f, 1.0f, 0);
	}
}

/* the castle at the track's far end, if the scene has one: its picture,
 * and where it stands */
static int castle_id(const VIEW *v)
{
	int id = have(el(P3E_CASTLE)) ? el(P3E_CASTLE) :
	         v->element == 0 ? P3T_SKYCASTLE : v->element == 3 ? P3T_CASTLE : -1;
	if (id < 0 || g_tex[id] == g_tex[P3T_NONE] || g_tm[id][1] <= 0)
		return -1;
	return id;
}

static float castle_z(const VIEW *v)
{
	return v->fogz * 0.72f;
}

/* the belts stop this far short of the castle: the last stretch is paved
 * across, the road running on into the castle's bridge */
#define BELT_STOP 1600.0f

static void build_ground(const VIEW *v)
{
	float zn = v->camz + v->znear * 0.5f, zf = v->camz + v->fogz * 1.6f;
	/* with a castle the track ends at it: its own bridge carries on (the
	 * track running on behind it showed past its sides, higher up) */
	float zbelt = zf;
	if (castle_id(v) >= 0) {
		zf = fminf(zf, castle_z(v));
		zbelt = fmaxf(zn, zf - BELT_STOP);
	}
	float tw = v->tw, gw = v->gw, seam = v->seam, slab = v->slab, mid = tw - gw;
	static const int el_tex[4] = { P3T_CLOUDS, P3T_WATER, P3T_EARTH, P3T_LAVA };
	static const float el_rep[4] = { 450, 900, 600, 500 };
	int tex = el_tex[v->element & 3];
	float rep = el_rep[v->element & 3];
	/* the scene's own paving if it has one, else the common one */
	int road = have(el(P3E_ROAD)) ? el(P3E_ROAD) : have(P3T_ROAD2) ? P3T_ROAD2 : P3T_ROAD;
	float road_rep = road == P3T_ROAD ? 200 : 260;
	/* with the scene's own paving the kerb stones take its colour */
	unsigned kt = 0xFFFFFF, kf = 0x8A8A8A, ki = 0x6A6A6A;
	if (road == el(P3E_ROAD) && g_tm[road][3] == 1) {
		unsigned r = (unsigned) g_tm[road][0] & 255, g = (unsigned) g_tm[road][1] & 255,
		         b = (unsigned) g_tm[road][2] & 255;
		kt = r << 16 | g << 8 | b;
		kf = (r * 138 / 255) << 16 | (g * 138 / 255) << 8 | (b * 138 / 255);
		ki = (r * 106 / 255) << 16 | (g * 106 / 255) << 8 | (b * 106 / 255);
	}
	int balus = have(el(P3E_BALUS)) ? el(P3E_BALUS) : have(P3T_BALUSTRADE) ? P3T_BALUSTRADE : -1;
	int belt = have(P3T_BELT2) ? P3T_BELT2 : P3T_BELT;
	int edge = have(P3T_KERB2) ? P3T_KERB2 : P3T_EDGE;

	if (have(el(P3E_GROUND))) {
		tex = el(P3E_GROUND);
		rep = 3200;
	}
	float sz = v->element == 1 ? (float) v->t * 3 : v->element == 2 ? (float) v->t * 2 : (float) v->t;
	float drift = v->element == 0 ? (float) (v->t / 4) : 0;

	/* the element, below the track: the track stands over it */
	sz = fmodf(sz, rep * 64);
	/* it runs out nearly to the horizon (the far plane is set for it in
	 * render()), so the panorama's foot meets it with no band between */
	ground(tex, -150, -200000, 200000, zn, v->camz + 70000.0f, rep, rep, fmodf(drift, rep), sz,
	       0xFFFFFF, v->element == 2 ? 1.0f : 0.0f);
	/* the middle path: cobbles, still (the swarm walks over it) */
	ground(road, 0, -mid, mid, zn, zf, road_rep, road_rep, 0, 0, 0xFFFFFF, 0);
	/* the seams */
	ground(P3T_NONE, 0.5f, -mid - seam, -mid, zn, zbelt, 1, 1, 0, 0, 0x141414, 0);
	ground(P3T_NONE, 0.5f, mid, mid + seam, zn, zbelt, 1, 1, 0, 0, 0x141414, 0);
	/* the apron in front of the squad, the roller's shadow, the belts */
	for (int side = 0; side < 2; side++) {
		float x0 = side ? mid + seam : -tw, x1 = side ? tw : -mid - seam;
		float d = (float) (side ? v->dist_r : v->dist_l), along = (gw - seam) * 800.0f / 512.0f;
		ground(road, 0, x0, x1, zn, v->endz - 24, road_rep, road_rep, 0, 0, 0xFFFFFF, 0);
		ground(P3T_NONE, 0.2f, x0, x1, v->endz - 24, v->endz, 1, 1, 0, 0, 0x181410, 0);
		ground(belt, 0, x0, x1, v->endz, zbelt, gw - seam, along, x0,
		       -fmodf(d, along * 64), 0xFFFFFF, 0);
		/* past the belts' end, paving across, the seam and the belt lane's
		 * own side included, to the castle */
		if (zbelt < zf)
			ground(road, 0, side ? mid : -tw, side ? tw : -mid, zbelt, zf, road_rep, road_rep,
			       0, 0, 0xFFFFFF, 0);
	}
	/* the kerbs: the edge stones, a little raised, with a face down to the
	 * element below */
	for (int side = 0; side < 2; side++) {
		float x0 = side ? tw : -tw - slab, x1 = side ? tw + slab : -tw;
		float along = slab * 766.0f / 124.0f;
		ground(edge, 6, x0, x1, zn, zf, slab, along, x0, 0, kt, 0);
		float xo = side ? x1 : x0;
		const float P[4][3] = { { xo, 6, zn }, { xo, 6, zf }, { xo, -150, zf }, { xo, -150, zn } };
		const float UV[4][2] = { { 0, zn / along }, { 0, zf / along }, { 1, zf / along },
		                         { 1, zn / along } };
		quad(&b_world[edge], P, UV, kf, 1.0f, 1.0f, 0);
		/* the kerb's inner face, the 6 units up from the track */
		float xi = side ? x0 : x1;
		const float Q[4][3] = { { xi, 0, zn }, { xi, 0, zf }, { xi, 6, zf }, { xi, 6, zn } };
		quad(&b_world[edge], Q, UV, ki, 1.0f, 1.0f, 0);
		/* the balustrade along the edge */
		if (balus >= 0 && g_tm[balus][3] >= 2)
			build_balus(v, balus, side, zn, zf);
		else if (balus >= 0) {
			float bx = side ? tw + slab * 0.55f : -tw - slab * 0.55f, bh = 46;
			float L = bh * (float) g_tw[balus] / (float) g_th[balus];
			const float B[4][3] = { { bx, 6, zn }, { bx, 6, zf }, { bx, 6 + bh, zf }, { bx, 6 + bh, zn } };
			const float BU[4][2] = { { zn / L, 1 }, { zf / L, 1 }, { zf / L, 0 }, { zn / L, 0 } };
			quad(&b_world[balus], B, BU, 0xFFFFFF, 1.0f, 1.0f, 0);
		}
	}
}

/* the castle at the end of the road: its bridge's end on the track */
static void build_castle(const VIEW *v)
{
	int id = castle_id(v);
	if (id < 0)
		return;
	float z = castle_z(v);
	float hw = 2.0f * (v->tw + v->slab) * 1000.0f / (float) g_tm[id][1];   /* its height */
	float ww = hw * (float) g_tw[id] / (float) g_th[id];
	float y0 = -hw * (1000.0f - (float) g_tm[id][0]) / 1000.0f;
	float x0 = -ww * (float) g_tm[id][2] / 1000.0f;
	const float P[4][3] = { { x0, y0, z }, { x0 + ww, y0, z }, { x0 + ww, y0 + hw, z }, { x0, y0 + hw, z } };
	static const float UV[4][2] = { { 0, 1 }, { 1, 1 }, { 1, 0 }, { 0, 0 } };
	quad(&b_world[id], P, UV, 0xFFFFFF, 1.0f, 1.0f, 2.0f);
}

/* a box: front face (towards the camera, or +x) textured, the rest plain */
static void build_box(const VIEW *v, const unsigned char *r)
{
	float x0 = (float) s32(r), y0 = (float) s32(r + 4), z0 = (float) s32(r + 8);
	float x1 = (float) s32(r + 12), y1 = (float) s32(r + 16), z1 = (float) s32(r + 20);
	int tf = P3_GET16(r + 24), ts = P3_GET16(r + 26);
	unsigned long cf = P3_GET32(r + 28), cs = P3_GET32(r + 32);
	int fl = P3_GET16(r + 36);
	float lf = fl & P3B_GLOW ? 1.0f : 0.92f;
	static const float UZ[4][2] = { { 0, 0 }, { 0, 0 }, { 0, 0 }, { 0, 0 } };

	if (tf >= P3T_N) tf = 0;
	if (ts >= P3T_N) ts = 0;
	if (!(fl & P3B_FACE_RIGHT) && g_nocc < 1024 && v->have_cam &&
	    to_screen(v, x0, y0, x1, y1, z0, &g_occ[g_nocc]))
		g_nocc++;
	float u0 = 0, u1 = 1;
	if (tf == P3T_GATE && have(el(P3E_GATE)))
		tf = el(P3E_GATE);
	else if (tf >= P3T_GATE1 && tf <= P3T_GATE3) {
		/* a gate cracked: its stage of the scene's breaking sheet */
		int sh = P3T_GATED + (g_el & 3);
		if (have(sh)) {
			int nf = g_tm[sh][3] > 0 ? g_tm[sh][3] : 6;
			u0 = (float) (tf - P3T_GATE1 + 1) / (float) nf;
			u1 = u0 + 1.0f / (float) nf;
			tf = sh;
		} else
			tf = have(el(P3E_GATE)) ? el(P3E_GATE) : P3T_GATE;
	} else if (tf >= P3T_WALL0 && tf <= P3T_WALL4 && have(P3T_WALLD)) {
		u0 = (float) (tf - P3T_WALL0) / 5.0f;
		u1 = u0 + 0.2f;
		tf = P3T_WALLD;
	}
	if (tf == P3T_PORTAL && have(P3T_PORTAL2) && (fl & P3B_FACE_RIGHT)) {
		/* the painted arch's front (CROWD3D.PAK cuts it out, straightened),
		 * along the edge facing the track: seen from the track its left is
		 * the far end. Its thickness: the same picture in slices back to
		 * x0, darker. The soldiers wait behind its plasma and step out of
		 * it towards the track */
		/* animated (portal.gif): a grid of frames, played at 10 a second */
		float fu0 = 0, fu1 = 1, fv0 = 0, fv1 = 1;
		int nf = g_tm[P3T_PORTAL2][3], cols = g_tm[P3T_PORTAL2][0], rows = g_tm[P3T_PORTAL2][1];
		if (nf > 1 && cols > 0 && rows > 0) {
			int f = (int) ((g_t * 10 / 67) % nf);
			float cw = 1.0f / (float) cols, ch = 1.0f / (float) rows;
			float pu = 2.0f / (float) g_tw[P3T_PORTAL2], pv = 2.0f / (float) g_th[P3T_PORTAL2];
			fu0 = (float) (f % cols) * cw + pu;
			fu1 = fu0 + cw - 2 * pu;
			fv0 = (float) (f / cols) * ch + pv;
			fv1 = fv0 + ch - 2 * pv;
		}
		const float PU[4][2] = { { fu1, fv1 }, { fu0, fv1 }, { fu0, fv0 }, { fu1, fv0 } };
		for (int k = 0; k <= 6; k++) {
			float x = x1 - (x1 - x0) * 0.5f * (float) k / 6.0f;
			const float P[4][3] = { { x, y0, z0 }, { x, y0, z1 }, { x, y1, z1 }, { x, y1, z0 } };
			quad(&b_world[P3T_PORTAL2], P, PU, 0xFFFFFF, 1.0f, k ? 0.8f : 1.0f, 0);
		}
		return;
	}
	if (ts == P3T_WALL0 && tf == P3T_WALLD)
		ts = P3T_NONE;
	const float UV[4][2] = { { u0, 1 }, { u1, 1 }, { u1, 0 }, { u0, 0 } };
	if (fl & P3B_FACE_RIGHT) {
		const float P[4][3] = { { x1, y0, z0 }, { x1, y0, z1 }, { x1, y1, z1 }, { x1, y1, z0 } };
		quad(&b_world[tf], P, UV, cf, 1.0f, lf, 0);
		/* its near end: plain, unless the face is a cut-out (the portal
		 * stands along the edge as its picture alone) */
		if (!(g_talpha[tf] && tf)) {
			const float F[4][3] = { { x0, y0, z0 }, { x1, y0, z0 }, { x1, y1, z0 }, { x0, y1, z0 } };
			quad(&b_world[ts], F, UZ, cs, 1.0f, 0.7f, 0);
		}
	} else {
		const float P[4][3] = { { x0, y0, z0 }, { x1, y0, z0 }, { x1, y1, z0 }, { x0, y1, z0 } };
		quad(&b_world[tf], P, UV, cf, 1.0f, lf, 0);
		/* the sides: the one the camera can see, by where it stands */
		if (g_talpha[tf] && tf) {
			/* a cut-out face (a gate's frame, a wall's stones): no plain
			 * sides (they stand up past the picture's outline as posts);
			 * the same picture again in slices to the back, darker, so it
			 * has depth */
			for (int k = 1; k <= 4; k++) {
				float z = z0 + (z1 - z0) * (float) k / 4.0f;
				const float B[4][3] = { { x0, y0, z }, { x1, y0, z }, { x1, y1, z }, { x0, y1, z } };
				quad(&b_world[tf], B, UV, cf, 1.0f, lf * (0.86f - 0.04f * (float) k), 0);
			}
		} else {
			const float L[4][3] = { { x0, y0, z0 }, { x0, y0, z1 }, { x0, y1, z1 }, { x0, y1, z0 } };
			const float R[4][3] = { { x1, y0, z0 }, { x1, y0, z1 }, { x1, y1, z1 }, { x1, y1, z0 } };
			quad(&b_world[ts], L, UZ, cs, 1.0f, 0.62f, 0);
			quad(&b_world[ts], R, UZ, cs, 1.0f, 0.75f, 0);
		}
	}
	if (!(fl & P3B_NOTOP) && !(g_talpha[tf] && tf)) {
		const float T[4][3] = { { x0, y1, z0 }, { x1, y1, z0 }, { x1, y1, z1 }, { x0, y1, z1 } };
		quad(&b_world[ts], T, UZ, cs, 1.0f, 1.0f, 0);
	}
}


static void build_sprite(const unsigned char *r)
{
	int tex = P3_GET16(r), fl = P3_GET16(r + 2);
	float x = (float) s32(r + 4), y = (float) s32(r + 8), z = (float) s32(r + 12);
	float w = (float) s32(r + 16), h = (float) s32(r + 20);
	unsigned long tint = P3_GET32(r + 24);
	float a = (float) P3_GET16(r + 28) / 256.0f;
	int frame = (int) P3_GET16(r + 30);
	static const float UV[4][2] = { { 0, 1 }, { 1, 1 }, { 1, 0 }, { 0, 0 } };
	const float P[4][3] = { { x - w / 2, y, z }, { x + w / 2, y, z }, { x + w / 2, y + h, z },
	                        { x - w / 2, y + h, z } };

	if (tex >= P3T_N) tex = 0;
	if (tex == P3T_ARROW && have(P3T_ARROW2))
		tex = P3T_ARROW2;
	if (tex >= P3T_EL && tex < P3T_EL + 4 * P3E_N &&
	    ((tex - P3T_EL) % P3E_N == P3E_OBST1 || (tex - P3T_EL) % P3E_N == P3E_OBST2)) {
		/* an obstacle: as wide as the game says, as tall as its picture
		 * (or the game's height without one); a soft shadow under it, and
		 * the hazards' own motion - the tornado and the whirlpool churn,
		 * the brazier flickers, the pillar stands */
		int part = (tex - P3T_EL) % P3E_N, el = (tex - P3T_EL) / P3E_N;
		float t = (float) g_t, wob = 1, br = 1;
		if (have(tex))
			h = w * (float) g_th[tex] / (float) g_tw[tex];
		else
			tex = P3T_NONE;
		if (part == P3E_OBST2 && (el == 0 || el == 1))
			wob = 1.0f + 0.07f * sinf(t * 0.31f + x * 0.01f);
		if (part == P3E_OBST2 && el == 3)
			br = 1.0f + 0.12f * sinf(t * 0.9f + x) + 0.08f * sinf(t * 2.3f);
		/* y: how far it is sunk into the ground, in 1/1000 of its height
		 * (it rises out of it and sinks back; the path hides the rest); its
		 * shadow comes and goes with it */
		float up = 1.0f + (y < -1000 ? -1000 : y > 0 ? 0 : y) / 1000.0f;
		spr_add(P3T_NONE, 0, x, 0.5f, z + 1, w * 1.1f, w * 0.45f, 0x000000, 0.5f * up, 1.0f);
		g_spr[g_nspr - 1].flat = 1;
		spr_add(tex, 0, x, -(1.0f - up) * h * (2.0f - wob), z, w * wob, h * (2.0f - wob), tint, a, br);
		return;
	}
	if (!(fl & P3S_ADD)) {
		if (w <= 0 && have(tex))
			w = spr_w(tex, h);
		spr_add(tex, frame, x, y, z, w, h, tint, a, 1.0f);
		return;
	}
	/* light (added): a sheet's frame; no width = the frame's own shape;
	 * m[1] = the row y stands for, thousandths of the height up from the
	 * bottom (the column's pool of light on the ground) */
	if (have(tex)) {
		int nf = g_tm[tex][3] > 0 ? g_tm[tex][3] : 1;
		float u0 = (float) (frame % nf) / (float) nf, u1 = u0 + 1.0f / (float) nf;
		if (w <= 0)
			w = spr_w(tex, h);
		y -= h * (float) g_tm[tex][1] / 1000.0f;
		const float UVf[4][2] = { { u0, 1 }, { u1, 1 }, { u1, 0 }, { u0, 0 } };
		const float Pf[4][3] = { { x - w / 2, y, z }, { x + w / 2, y, z }, { x + w / 2, y + h, z },
		                         { x - w / 2, y + h, z } };
		quad(&b_add[tex], Pf, UVf, tint, a, 1.0f, 0);
		return;
	}
	quad(&b_add[tex], P, UV, tint, a, 1.0f, 0);
}

/* the HUD: rectangles in the order the game drew them, in runs of solid
 * and half-tone (the game's blend()) - drawn run by run, as one blend */
static int seg_at[4096], seg_half[4096], n_seg;

static void build_rect2d(const unsigned char *r)
{
	float x = (float) s16(r), y = (float) s16(r + 2), w = (float) s16(r + 4), h = (float) s16(r + 6);
	unsigned long c = P3_GET32(r + 8);
	float a = (float) P3_GET16(r + 12) / 256.0f;
	int half = a < 0.98f;
	static const float UV[4][2] = { { 0, 0 }, { 0, 0 }, { 0, 0 }, { 0, 0 } };
	const float P[4][3] = { { x, y, 0 }, { x + w, y, 0 }, { x + w, y + h, 0 }, { x, y + h, 0 } };

	if (!n_seg || seg_half[n_seg - 1] != half) {
		if (n_seg >= 4096)
			return;
		seg_at[n_seg] = b_2d.n;
		seg_half[n_seg++] = half;
	}
	quad(&b_2d, P, UV, c, a > 1.0f ? 1.0f : a, 1.0f, 0);
}

/* all of a frame's world batches in one buffer, uploaded once */
static WV *g_all;
static int g_allcap, g_first[2][P3T_N], g_2d_end;

static void upload(void)
{
	int n = 0;

	for (int k = 0; k < 2; k++)
		for (int t = 0; t < P3T_N; t++)
			n += (k ? b_add : b_world)[t].n;
	n += b_2d.n;
	if (n > g_allcap) {
		g_allcap = n * 2 + 1024;
		g_all = realloc(g_all, sizeof(WV) * (size_t) g_allcap);
		if (!g_all)
			fail("out of memory");
	}
	n = 0;
	for (int k = 0; k < 2; k++)
		for (int t = 0; t < P3T_N; t++) {
			BATCH *b = &(k ? b_add : b_world)[t];
			g_first[k][t] = n;
			if (b->n)
				memcpy(g_all + n, b->v, sizeof(WV) * (size_t) b->n);
			n += b->n;
		}
	if (b_2d.n)
		memcpy(g_all + n, b_2d.v, sizeof(WV) * (size_t) b_2d.n);
	for (int i = 0; i < n_seg; i++)
		seg_at[i] += n;
	n += b_2d.n;
	g_2d_end = n;
	glBindBuffer(GL_ARRAY_BUFFER, vbo_w);
	glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr) (sizeof(WV) * (size_t) n), g_all, GL_STREAM_DRAW);
}

static void draw_batches(int additive, const float *m, const VIEW *v)
{
	BATCH *b = additive ? b_add : b_world;

	glUseProgram(p_w);
	glUniformMatrix4fv(glGetUniformLocation(p_w, "M"), 1, 0, m);
	glUniform1f(glGetUniformLocation(p_w, "camz"), v->camz);
	glUniform1f(glGetUniformLocation(p_w, "fogz"), v->fogz);
	glUniform1f(glGetUniformLocation(p_w, "premul"), additive ? 1.0f : 0.0f);
	float hz[4];
	rgbf(v->haze, 1, hz);
	glUniform3f(glGetUniformLocation(p_w, "haze"), hz[0], hz[1], hz[2]);
	glUniform1i(glGetUniformLocation(p_w, "tex"), 0);
	fog_uniforms(p_w);
	glBindVertexArray(vao_w);
	for (int t = 0; t < P3T_N; t++) {
		if (!b[t].n)
			continue;
		glUniform1f(glGetUniformLocation(p_w, "atest"), additive ? -1.0f : g_talpha[t] ? 0.5f : -1.0f);
		glBindTexture(GL_TEXTURE_2D, additive && t == P3T_NONE ? g_dot : g_tex[t]);
		glDrawArrays(GL_TRIANGLES, g_first[additive][t], b[t].n);
	}
}

/* a small 2D batch of its own (the sky), uploaded and drawn now */
static float g_2lod = -1;          /* draw_2d_now's mip level; -1 the usual */
static void draw_2d_now(BATCH *b, int tex, float atest, const VIEW *v)
{
	if (!b->n)
		return;
	glUseProgram(p_2);
	glUniform2f(glGetUniformLocation(p_2, "scr"), (float) v->w, (float) v->h);
	glUniform1i(glGetUniformLocation(p_2, "tex"), 0);
	glUniform1f(glGetUniformLocation(p_2, "atest"), atest);
	glUniform1f(glGetUniformLocation(p_2, "lodf"), g_2lod);
	glBindTexture(GL_TEXTURE_2D, g_tex[tex]);
	glBindVertexArray(vao_w);
	glBindBuffer(GL_ARRAY_BUFFER, vbo_w);
	glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr) (sizeof(WV) * (size_t) b->n), b->v, GL_STREAM_DRAW);
	glDrawArrays(GL_TRIANGLES, 0, b->n);
}

/* --test's stage times: each stage finished (glFinish) before the next */
static int g_prof;
static double g_pt[8];
static const char *g_pname[8] = { "list, batches (CPU)", "sky, horizon", "world", "figures",
                                  "glows", "HUD", "channel order", "" };
static void mark(int k, double *t)
{
	if (!g_prof)
		return;
	glFinish();
	double n = now_ms();
	g_pt[k] += n - *t;
	*t = n;
}

/* draw one list; the picture ends up in fbo_s. 0 if the list is no good */
static int render(const unsigned char *L, unsigned long len)
{
	double pt = now_ms();
	VIEW v;


	memset(&v, 0, sizeof v);
	if (len < 12 || P3_GET32(L) != PS3D_MAGIC || P3_GET16(L + 4) != PS3D_VERSION)
		return 0;
	if (P3_GET32(L + 8) < len)
		len = P3_GET32(L + 8);
	for (int t = 0; t < P3T_N; t++)
		b_world[t].n = b_add[t].n = 0;
	b_2d.n = 0;
	n_seg = 0;
	g_ninst = 0;
	g_nspr = 0;
	g_nocc = g_ntxt = 0;

	/* where the squad aims: the nearest of the enemy, across the track
	 * (the mean x of those within 300 of the nearest one) */
	{
		float zmin = 1e9f, sx = 0;
		int n = 0;
		for (int pass = 0; pass < 2; pass++)
			for (unsigned long at = 12; at + 4 <= len;) {
				const unsigned char *r = L + at;
				unsigned type = P3_GET16(r), rl = P3_GET16(r + 2);
				if (rl < 4 || at + rl > len)
					break;
				at += rl;
				if (type != P3_FIG || rl < 4 + 16 || P3_GET16(r + 4) == P3M_SOLDIER ||
				    P3_GET16(r + 6) == P3A_FALL)
					continue;
				float z = (float) s32(r + 4 + 12);
				if (z <= 0)
					continue;
				if (!pass) {
					if (z < zmin)
						zmin = z;
				} else if (z < zmin + 300) {
					sx += (float) s32(r + 4 + 4);
					n++;
				}
			}
		g_aimx = n ? sx / (float) n : 0;
	}

	/* the camera and the scene come first; everything else is batched */
	for (unsigned long at = 12; at + 4 <= len;) {
		const unsigned char *r = L + at;
		unsigned type = P3_GET16(r), rl = P3_GET16(r + 2);
		if (rl < 4 || at + rl > len)
			break;
		r += 4;
		switch (type) {
		case P3_CAMERA:
			v.camx = (float) s32(r); v.camy = (float) s32(r + 4); v.camz = (float) s32(r + 8);
			v.f = (float) s32(r + 12);
			v.cx = (float) s16(r + 16); v.hor = (float) s16(r + 18);
			v.w = s16(r + 20); v.h = s16(r + 22);
			v.znear = (float) s32(r + 24); v.zfar = (float) s32(r + 28);
			if (v.zfar < 80000)       /* the element's plane runs out to 70000 */
				v.zfar = 80000;
			v.have_cam = 1;
			break;
		case P3_SCENE:
			v.element = P3_GET16(r);
			g_el = v.element;
			v.sky = P3_GET32(r + 4); v.haze = P3_GET32(r + 8); v.voidc = P3_GET32(r + 12);
			v.t = s32(r + 16); v.dist = s32(r + 20); v.dist_l = s32(r + 24); v.dist_r = s32(r + 28);
			v.tw = s16(r + 32); v.gw = s16(r + 34); v.seam = s16(r + 36); v.slab = s16(r + 38);
			v.rail = s16(r + 40); v.endz = s16(r + 42);
			v.fogz = (float) s32(r + 44);
			v.have_scene = 1;
			g_t = v.t;
			break;
		case P3_BOX:
			build_box(&v, r);
			break;
		case P3_FIG: {
			int model = P3_GET16(r), anim = P3_GET16(r + 2);
			float x = (float) s32(r + 4), y = (float) s32(r + 8), z = (float) s32(r + 12);
			float h = (float) s32(r + 16);
			float ph = (float) s16(r + 20) / 256.0f, face = (float) s16(r + 22) * 3.14159265f / 180.0f;
			unsigned long tint = P3_GET32(r + 24);
			float flash = (float) P3_GET16(r + 28) / 256.0f, sq = (float) P3_GET16(r + 30) / 256.0f;
			float par = anim == P3A_FALL ? (float) s16(r + 32) / 72.0f : (float) s16(r + 32) / 256.0f;
			g_el = v.element;
			if (fig_sprite(model, anim, x, y, z, h, s16(r + 20) & 255, par, tint, flash, sq, v.t,
			               s16(r + 34)))
				break;
			inst_add(x, y, z, h / 2.35f, ph, face, (float) anim, par, tint, flash, sq,
			         model == P3M_GIANT ? 1.35f : 1.0f);
			break;
		}
		case P3_SPRITE:
			build_sprite(r);
			break;
		case P3_RECT2D:
			build_rect2d(r);
			break;
		case P3_TEXT3D:
			/* after all the boxes: see text_shows() */
			if (4 + 28 + (int) P3_GET16(r + 24) <= (int) rl && g_ntxt < 1024)
				g_txt[g_ntxt++] = r;
			break;
		default:
			break;                  /* a newer kind: skipped */
		}
		at += rl;
	}
	if (!v.have_cam || !v.have_scene || v.w < 16 || v.h < 16 || v.w > PS3D_MAX_W || v.h > PS3D_MAX_H)
		return 0;
	g_el = v.element;
	for (int i = 0; i < g_ntxt; i++) {
		const unsigned char *r = g_txt[i];
		int n = P3_GET16(r + 24);
		if (!text_font(&v, (const char *) r + 28, n, (float) s32(r), (float) s32(r + 4),
		               (float) s32(r + 8), (float) s32(r + 12)))
			text3d((const char *) r + 28, n, (float) s32(r), (float) s32(r + 4),
			       (float) s32(r + 8), (float) s32(r + 12), P3_GET32(r + 16), P3_GET32(r + 20));
	}
	/* a panorama with its own sky sets the haze: its foot's colour, so the
	 * far ground fades into the painting */
	g_el = v.element;
	if (have(el(P3E_HORIZON)) && g_tm[el(P3E_HORIZON)][3] == 1)
		v.haze = (unsigned long) (g_tm[el(P3E_HORIZON)][0] & 255) << 16 |
		         (unsigned long) (g_tm[el(P3E_HORIZON)][1] & 255) << 8 |
		         (unsigned long) (g_tm[el(P3E_HORIZON)][2] & 255);
	build_ground(&v);
	build_castle(&v);

	fb_size(v.w, v.h);
	glBindFramebuffer(GL_FRAMEBUFFER, fbo_s);
	glViewport(0, 0, v.w, v.h);
	glDisable(GL_CULL_FACE);
	glDisable(GL_BLEND);
	glDepthMask(GL_TRUE);
	glClear(GL_DEPTH_BUFFER_BIT);
	glDisable(GL_DEPTH_TEST);
	glActiveTexture(GL_TEXTURE0);
	mark(0, &pt);

	/* the sky: a gradient down to the horizon and a band of haze under
	 * it (the ground covers the rest); the horizon's hills, cut out */
	{
		static BATCH sky;
		static const float UV[4][2] = { { 0, 0 }, { 0, 0 }, { 0, 0 }, { 0, 0 } };
		float W = (float) v.w, H = (float) v.h, hz = v.hor + 1, hb = hz + H * 0.08f;
		const float A[4][3] = { { 0, 0, 0 }, { W, 0, 0 }, { W, hz, 0 }, { 0, hz, 0 } };
		const float B[4][3] = { { 0, hz, 0 }, { W, hz, 0 }, { W, hb, 0 }, { 0, hb, 0 } };
		float c[4];

		sky.n = 0;
		g_pr[0] = g_pr[1] = g_pr[2] = g_pr[3] = 0;
		g_pano_tex = P3T_NONE;
		quad(&sky, A, UV, v.sky, 1, 1, 0);
		rgbf(v.haze, 1, c);
		for (int i = 0; i < 6; i++)     /* the bottom of the gradient: haze */
			if (sky.v[i].p[1] > 0)
				memcpy(sky.v[i].c, c, sizeof c);
		quad(&sky, B, UV, v.haze, 1, 1, 0);
		draw_2d_now(&sky, P3T_NONE, -1.0f, &v);
		sky.n = 0;
		int ht = P3T_HILLS_AIR + (v.element & 3);
		if (have(el(P3E_HORIZON))) {
			/* the element's panorama, standing on the horizon */
			static const float HUV[4][2] = { { 0, 0 }, { 1, 0 }, { 1, 1 }, { 0, 1 } };
			int t = el(P3E_HORIZON);
			/* its painted part fills the sky down to the horizon, the foot
			 * a little below it (the ground covers that) */
			float ih = hz * 1.2f, iw = ih * (float) g_tw[t] / (float) g_th[t];
			float top = hz + ih * 0.08f - ih, x0 = (W - iw) / 2;
			const float P[4][3] = { { x0, top, 0 }, { x0 + iw, top, 0 }, { x0 + iw, top + ih, 0 },
			                        { x0, top + ih, 0 } };
			quad(&sky, P, HUV, 0xFFFFFF, 1, 1, 0);
			if (g_tm[t][3] == 1) {
				g_pr[0] = x0; g_pr[1] = iw; g_pr[2] = 1; g_pr[3] = 1;
				g_pr2[0] = top; g_pr2[1] = ih; g_pr2[2] = top + ih;
				g_pano_tex = t;
			}
			/* with its own sky: mirrored copies either side, out to the
			 * screen's edges, so the sky runs on with no join */
			for (int k = 1; g_tm[t][3] == 1 && (x0 - (float) (k - 1) * iw > 0 ||
			                                    x0 + (float) k * iw < W) && k < 6; k++) {
				float u = (k & 1) ? 1.0f : 0.0f, u2 = 1.0f - u;
				const float MUV[4][2] = { { u, 0 }, { u2, 0 }, { u2, 1 }, { u, 1 } };
				for (int sgn = -1; sgn <= 1; sgn += 2) {
					float xa = x0 + (float) (sgn * k) * iw;
					const float Q[4][3] = { { xa, top, 0 }, { xa + iw, top, 0 }, { xa + iw, top + ih, 0 },
					                        { xa, top + ih, 0 } };
					quad(&sky, Q, MUV, 0xFFFFFF, 1, 1, 0);
				}
			}
			glEnable(GL_BLEND);
			glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
			draw_2d_now(&sky, t, 0.01f, &v);
			glDisable(GL_BLEND);
		} else if (g_tw[ht] > 8) {
			static const float HUV[4][2] = { { 0, 0 }, { 1, 0 }, { 1, 1 }, { 0, 1 } };
			float hh = H * 0.15f;
			const float P[4][3] = { { 0, hz - hh, 0 }, { W, hz - hh, 0 }, { W, hz, 0 }, { 0, hz, 0 } };
			quad(&sky, P, HUV, 0xFFFFFF, 1, 1, 0);
			draw_2d_now(&sky, ht, 0.5f, &v);
		}
	}
	mark(1, &pt);

	float m[16];
	matrix(&v, m);
	upload();
	glEnable(GL_DEPTH_TEST);
	glDepthFunc(GL_LEQUAL);
	draw_batches(0, m, &v);
	mark(2, &pt);

	if (g_ninst) {
		glUseProgram(p_f);
		glUniformMatrix4fv(glGetUniformLocation(p_f, "M"), 1, 0, m);
		glUniform1f(glGetUniformLocation(p_f, "camz"), v.camz);
		glUniform1f(glGetUniformLocation(p_f, "fogz"), v.fogz);
		float hz[4];
		rgbf(v.haze, 1, hz);
		glUniform3f(glGetUniformLocation(p_f, "haze"), hz[0], hz[1], hz[2]);
		fog_uniforms(p_f);
		glBindVertexArray(vao_fig);
		glBindBuffer(GL_ARRAY_BUFFER, vbo_inst);
		glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr) (sizeof(float) * 16 * (size_t) g_ninst), g_inst,
		             GL_STREAM_DRAW);
		glDrawArraysInstanced(GL_TRIANGLES, 0, n_fig, g_ninst);
	}
	mark(3, &pt);

	/* the cut-out pictures, far to near, blended */
	if (g_nspr) {
		spr_build();
		glUseProgram(p_w);
		glUniformMatrix4fv(glGetUniformLocation(p_w, "M"), 1, 0, m);
		glUniform1f(glGetUniformLocation(p_w, "camz"), v.camz);
		glUniform1f(glGetUniformLocation(p_w, "fogz"), v.fogz);
		glUniform1f(glGetUniformLocation(p_w, "premul"), 0.0f);
		glUniform1f(glGetUniformLocation(p_w, "atest"), 0.02f);
		float hz[4];
		rgbf(v.haze, 1, hz);
		glUniform3f(glGetUniformLocation(p_w, "haze"), hz[0], hz[1], hz[2]);
		glUniform1i(glGetUniformLocation(p_w, "tex"), 0);
		fog_uniforms(p_w);
		glBindVertexArray(vao_s);
		glBindBuffer(GL_ARRAY_BUFFER, vbo_s);
		glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr) (sizeof(WV) * (size_t) b_spr.n), b_spr.v, GL_STREAM_DRAW);
		glEnable(GL_BLEND);
		glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
		glDepthMask(GL_FALSE);
		for (int i = 0; i < n_run; i++) {
			int end = i + 1 < n_run ? run_at[i + 1] : b_spr.n;
			glBindTexture(GL_TEXTURE_2D, run_tex[i] == P3T_NONE ? g_dot : g_tex[run_tex[i]]);
			glDrawArrays(GL_TRIANGLES, run_at[i], end - run_at[i]);
		}
		glDepthMask(GL_TRUE);
		glDisable(GL_BLEND);
	}

	/* glows, added (premultiplied) */
	glEnable(GL_BLEND);
	glBlendFunc(GL_ONE, GL_ONE);
	glDepthMask(GL_FALSE);
	glBindBuffer(GL_ARRAY_BUFFER, vbo_w);
	draw_batches(1, m, &v);
	glDepthMask(GL_TRUE);
	mark(4, &pt);

	/* the HUD over it all */
	glDisable(GL_DEPTH_TEST);
	if (b_2d.n) {
		glEnable(GL_BLEND);
		glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
		glUseProgram(p_2);
		glUniform2f(glGetUniformLocation(p_2, "scr"), (float) v.w, (float) v.h);
		glUniform1i(glGetUniformLocation(p_2, "tex"), 0);
		glUniform1f(glGetUniformLocation(p_2, "atest"), -1.0f);
		glBindTexture(GL_TEXTURE_2D, g_tex[P3T_NONE]);
		glBindVertexArray(vao_w);
		glBindBuffer(GL_ARRAY_BUFFER, vbo_w);
		glDrawArrays(GL_TRIANGLES, seg_at[0], g_2d_end - seg_at[0]);
	}
	glDisable(GL_BLEND);
	mark(5, &pt);

	/* fVDI's channel order, into what is read back */
	glBindFramebuffer(GL_FRAMEBUFFER, fbo_o);
	glUseProgram(p_q);
	glBindTexture(GL_TEXTURE_2D, tex_s);
	glUniform1i(glGetUniformLocation(p_q, "tex"), 0);
	glBindVertexArray(vao_q);
	glDrawArrays(GL_TRIANGLES, 0, 6);
	mark(6, &pt);
	return 1;
}

static void read_back(void *dst)
{
	glBindFramebuffer(GL_FRAMEBUFFER, fbo_o);
	glPixelStorei(GL_PACK_ALIGNMENT, 4);
	glReadPixels(0, 0, fb_w, fb_h, GL_RGBA, GL_UNSIGNED_BYTE, dst);
}

/* -------------------------------------------------------------- main ---- */
static void pin(int core)
{
	cpu_set_t set;
	CPU_ZERO(&set);
	CPU_SET(core, &set);
	sched_setaffinity(0, sizeof set, &set);
}

static void aniso(float a)
{
	for (int t = 1; t < P3T_N; t++)
		if (g_tex[t] != g_tex[P3T_NONE] && !g_talpha[t]) {
			glBindTexture(GL_TEXTURE_2D, g_tex[t]);
			glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MAX_ANISOTROPY_EXT, a);
		}
}

/* draw a saved list reps times: the average of each stage, and the read
 * back, as the service does it; then again with anisotropic filtering off,
 * and with no HUD, so one run says where the time goes */
static int test(const char *list, const char *pak, const char *out, int reps)
{
	FILE *f = fopen(list, "rb");
	static unsigned char L[PS3D_LIST_BYTES], L2[PS3D_LIST_BYTES];
	size_t n;
	unsigned char *px = NULL;

	if (!f)
		fail("cannot open the list");
	n = fread(L, 1, sizeof L, f);
	fclose(f);
	pin(getenv("PS3D_CPU") ? atoi(getenv("PS3D_CPU")) : 1);
	gl_init();
	gl_objects();
	pak_load(pak);
	printf("anisotropic filtering: %s\n", g_aniso > 0 ? "4x" : "not available");

	/* the same list less its HUD rectangles */
	{
		size_t o = 12, k = 12;
		unsigned recs = 0;
		memcpy(L2, L, 12);
		while (o + 4 <= n) {
			unsigned rl = P3_GET16(L + o + 2);
			if (rl < 4 || o + rl > n)
				break;
			if (P3_GET16(L + o) != P3_RECT2D) {
				memcpy(L2 + k, L + o, rl);
				k += rl;
				recs++;
			}
			o += rl;
		}
		L2[6] = (unsigned char) (recs >> 8); L2[7] = (unsigned char) recs;
		L2[8] = (unsigned char) (k >> 24); L2[9] = (unsigned char) (k >> 16);
		L2[10] = (unsigned char) (k >> 8); L2[11] = (unsigned char) k;
	}
	static const char *vname[4] = { "as the game draws it", "anisotropic off", "no HUD",
	                                "whole frame, no stage stops" };
	for (int var = 0; var < 4; var++) {
		const unsigned char *Ls = var == 2 ? L2 : L;
		size_t ns = var == 2 ? (size_t) P3_GET32(L2 + 8) : n;
		double td = 0, tr = 0;
		if (var == 1)
			aniso(1.0f);
		if (var == 2 && g_aniso > 0)
			aniso(g_aniso);
		g_prof = var < 3;
		memset(g_pt, 0, sizeof g_pt);
		for (int i = 0; i <= reps; i++) {
			if (i == 1) {            /* the first warms the caches */
				memset(g_pt, 0, sizeof g_pt);
				td = tr = 0;
			}
			double a = now_ms();
			if (!render(Ls, ns))
				fail("the list is no good");
			glFinish();
			double b = now_ms();
			if (!px)
				px = malloc((size_t) fb_w * fb_h * 4);
			read_back(px);
			double c = now_ms();
			td += b - a;
			tr += c - b;
		}
		printf("\n%dx%d, %s (average of %d):\n", fb_w, fb_h, vname[var], reps);
		if (g_prof)
			for (int k = 0; k < 7; k++)
				printf("  %-22s %7.2f ms\n", g_pname[k], g_pt[k] / reps);
		printf("  %-22s %7.2f ms\n", "draw, all", td / reps);
		printf("  %-22s %7.2f ms\n", "read back", tr / reps);
		if (var == 0 && out) {
			FILE *o = fopen(out, "wb");
			if (o) {
				fprintf(o, "P6\n%d %d\n255\n", fb_w, fb_h);
				for (long i = 0; i < (long) fb_w * fb_h; i++)
					fwrite(px + i * 4 + 1, 1, 3, o);
				fclose(o);
			}
		}
	}
	return 0;
}

int main(int argc, char **argv)
{
	const char *shm = NULL, *pak = NULL;
	int fd = -1;

	if (argc >= 5 && !strcmp(argv[1], "--test"))
		return test(argv[2], argv[3], argv[4], argc > 5 ? atoi(argv[5]) : 1);
	for (int i = 1; i + 1 < argc; i += 2) {
		if (!strcmp(argv[i], "--shm")) shm = argv[i + 1];
		else if (!strcmp(argv[i], "--fd")) fd = atoi(argv[i + 1]);
		else if (!strcmp(argv[i], "--pak")) pak = argv[i + 1];
	}
	if (!shm || fd < 0 || !pak) {
		fprintf(stderr, "usage: ps3d --shm NAME --fd N --pak FILE | ps3d --test LIST PAK OUT [N]\n");
		return 2;
	}
	int sfd = shm_open(shm, O_RDWR, 0);
	if (sfd < 0)
		fail("cannot open the shared memory");
	g_shm = mmap(NULL, PS3D_SHM_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, sfd, 0);
	close(sfd);
	if (g_shm == MAP_FAILED || g_shm->magic != PS3D_SHM_MAGIC) {
		g_shm = NULL;
		fail("the shared memory is not ps3d's");
	}
	pin(getenv("PS3D_CPU") ? atoi(getenv("PS3D_CPU")) : 1);
	gl_init();
	gl_objects();
	pak_load(pak);
	__sync_synchronize();
	g_shm->state = PS3D_ST_READY;

	unsigned char *list = (unsigned char *) g_shm + g_shm->list_off;
	unsigned char *frame = (unsigned char *) g_shm + g_shm->frame_off;
	for (;;) {
		char c;
		ssize_t r = read(fd, &c, 1);
		if (r == 0)
			break;                  /* the emulator has gone */
		if (r < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		uint32_t serial = g_shm->list_serial;
		__sync_synchronize();
		if (serial == g_shm->done_serial)
			continue;
		double a = now_ms();
		int ok = render(list, g_shm->list_bytes);
		if (ok) {
			glFinish();
			double b = now_ms();
			read_back(frame);
			double e = now_ms();
			g_shm->frame_w = (uint32_t) fb_w;
			g_shm->frame_h = (uint32_t) fb_h;
			g_shm->draw_us = (uint32_t) ((b - a) * 1000);
			g_shm->read_us = (uint32_t) ((e - b) * 1000);
			g_shm->frames++;
		} else
			g_shm->frame_w = g_shm->frame_h = 0;
		__sync_synchronize();
		g_shm->done_serial = serial;
	}
	return 0;
}
