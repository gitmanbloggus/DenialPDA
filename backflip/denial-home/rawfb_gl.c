/* rawfb_gl — the tiny GL/EGL subset glasshome uses, rasterised in software
 * straight into a 16bpp raw framebuffer.
 *
 * Denial-mobile style drawing (quads, textured glass, alpha and additive
 * blends) with no GPU, no OSMesa and no EGL: only what
 * backflip/denial-home/glasshome.c actually calls is implemented, and the
 * framebuffer is /dev/fb0 (or a file for host testing).
 *
 * Coordinates are the app's: glOrtho(0, W, H, 0) so y grows downward and
 * the rasteriser works in screen space directly. Vertices are converted to
 * 16.16 fixed point; the scanline inside test and the attribute stepping
 * are integer.
 */
#include <EGL/egl.h>
#include <GL/gl.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#define RW 320
#define RH 480
#define RSTRIDE 320

/* msm7201a-mddi-fb: copy a raw user frame's rect to the MDP buffer */
struct msmfb_flush {
	uint32_t ptr, pitch, x, y, w, h;
};
#define MSMFB_FLUSH _IOW('m', 3, struct msmfb_flush)

enum { ST_TEXTURE = 1, ST_BLEND = 2, ST_SCISSOR = 4 };

struct rtex {
	GLuint id;
	int w, h;
	uint32_t *px;           /* RGBA8888 */
};

#define MAXTEX 96
static struct rtex tex[MAXTEX];
static int ntex;
static struct rtex *bound;

static int state = ST_BLEND;
static int blend_src = GL_SRC_ALPHA, blend_dst = GL_ONE_MINUS_SRC_ALPHA;
static int scissor[4] = { 0, 0, RW, RH };   /* x, y, w, h (y down) */
static float clear_color[4] = { 0, 0, 0, 1 };

static uint16_t *fb;            /* the frame we rasterise into */
static uint8_t *fbm;            /* /dev/fb0, fallback path only */
static int fb_fd = -1;
static int no_flush;
static int dirty[4];            /* x, y, w, h; w/h 0 = full frame */
static struct fb_var_screeninfo fbvar;
static size_t fb_bytes;

/* the client arrays the app sets up */
static const float *va_pos;
static const float *va_col;
static const float *va_uv;
static int vstride = 8, cstride = 4, tstride = 2;
static int arrays[3];           /* vertex, color, texcoord */

static inline uint16_t pack565(int r, int g, int b)
{
	if (r < 0) r = 0;
	if (r > 255) r = 255;
	if (g < 0) g = 0;
	if (g > 255) g = 255;
	if (b < 0) b = 0;
	if (b > 255) b = 255;
	return (uint16_t)((r >> 3) << 11 | (g >> 2) << 5 | (b >> 3));
}

static inline void put_px(int x, int y, int r, int g, int b, int a)
{
	uint16_t *d;

	if (x < scissor[0] || y < scissor[1] ||
	    x >= scissor[0] + scissor[2] || y >= scissor[1] + scissor[3])
		return;
	d = &fb[y * RSTRIDE + x];
	if (!(state & ST_BLEND) || a >= 255) {
		*d = pack565(r, g, b);
		return;
	}
	if (blend_src == GL_ONE && blend_dst == GL_ONE) {
		int dr = ((*d >> 11) & 31) * 255 / 31;
		int dg = ((*d >> 5) & 63) * 255 / 63;
		int db = (*d & 31) * 255 / 31;

		dr += r * a / 255;
		dg += g * a / 255;
		db += b * a / 255;
		*d = pack565(dr, dg, db);
		return;
	}
	{
		int dr = ((*d >> 11) & 31) * 255 / 31;
		int dg = ((*d >> 5) & 63) * 255 / 63;
		int db = (*d & 31) * 255 / 31;
		int ia = 255 - a;

		*d = pack565((r * a + dr * ia) / 255,
			     (g * a + dg * ia) / 255,
			     (b * a + db * ia) / 255);
	}
}

/* one triangle, screen-space, flat or textured.  Everything inside the
 * scanline runs on integer adds: the edge weights and the shaded
 * attributes are incremental, scaled by 1/16 px and 16.16. */
static void tri(const float *p0, const float *p1, const float *p2,
		const float *c0, const float *c1, const float *c2,
		const float *t0, const float *t1, const float *t2, int textured)
{
	int32_t x0 = (int32_t)(p0[0] * 16.0f), y0 = (int32_t)(p0[1] * 16.0f);
	int32_t x1 = (int32_t)(p1[0] * 16.0f), y1 = (int32_t)(p1[1] * 16.0f);
	int32_t x2 = (int32_t)(p2[0] * 16.0f), y2 = (int32_t)(p2[1] * 16.0f);
	int32_t A, dw0dx, dw1dx, dw2dx, dw0dy, dw1dy, dw2dy;
	int minx, maxx, miny, maxy;
	int64_t ur[3], vr[3], cr[3], cg[3], cb[3], ca[3];
	int64_t dux, dvx, drx, dgx, dbx, dax;
	int64_t duy, dvy, dry, dgy, dby, day;
	int flat;

	A = (x1 - x0) * (y2 - y0) - (y1 - y0) * (x2 - x0);
	if (!A)
		return;
	if (A < 0) {
		int32_t tx = x1, ty = y1;
		const float *tp = p1, *tc = c1, *tt = t1;

		x1 = x2; y1 = y2;
		x2 = tx; y2 = ty;
		p1 = p2; c1 = c2; t1 = t2;
		p2 = tp; c2 = tc; t2 = tt;
		A = -A;
	}
	(void)p1; (void)p2;
	minx = (x0 < x1 ? (x0 < x2 ? x0 : x2) : (x1 < x2 ? x1 : x2)) >> 4;
	maxx = (x0 > x1 ? (x0 > x2 ? x0 : x2) : (x1 > x2 ? x1 : x2)) >> 4;
	miny = (y0 < y1 ? (y0 < y2 ? y0 : y2) : (y1 < y2 ? y1 : y2)) >> 4;
	maxy = (y0 > y1 ? (y0 > y2 ? y0 : y2) : (y1 > y2 ? y1 : y2)) >> 4;
	if (minx < scissor[0]) minx = scissor[0];
	if (miny < scissor[1]) miny = scissor[1];
	if (maxx > scissor[0] + scissor[2] - 1) maxx = scissor[0] + scissor[2] - 1;
	if (maxy > scissor[1] + scissor[3] - 1) maxy = scissor[1] + scissor[3] - 1;
	if (maxx < minx || maxy < miny)
		return;

	cr[0] = (int64_t)(c0[0] * 65280.0f);
	cg[0] = (int64_t)(c0[1] * 65280.0f);
	cb[0] = (int64_t)(c0[2] * 65280.0f);
	ca[0] = (int64_t)(c0[3] * 65280.0f);
	cr[1] = (int64_t)(c1[0] * 65280.0f);
	cg[1] = (int64_t)(c1[1] * 65280.0f);
	cb[1] = (int64_t)(c1[2] * 65280.0f);
	ca[1] = (int64_t)(c1[3] * 65280.0f);
	cr[2] = (int64_t)(c2[0] * 65280.0f);
	cg[2] = (int64_t)(c2[1] * 65280.0f);
	cb[2] = (int64_t)(c2[2] * 65280.0f);
	ca[2] = (int64_t)(c2[3] * 65280.0f);
	ur[0] = (int64_t)(t0[0] * 65536.0f);
	vr[0] = (int64_t)(t0[1] * 65536.0f);
	ur[1] = (int64_t)(t1[0] * 65536.0f);
	vr[1] = (int64_t)(t1[1] * 65536.0f);
	ur[2] = (int64_t)(t2[0] * 65536.0f);
	vr[2] = (int64_t)(t2[1] * 65536.0f);

	dw0dx = -(y2 - y1); dw0dy = (x2 - x1);
	dw1dx = -(y0 - y2); dw1dy = (x0 - x2);
	dw2dx = -(y1 - y0); dw2dy = (x1 - x0);
	dux = (ur[0] * dw0dx + ur[1] * dw1dx + ur[2] * dw2dx) * 16 / A;
	dvx = (vr[0] * dw0dx + vr[1] * dw1dx + vr[2] * dw2dx) * 16 / A;
	drx = (cr[0] * dw0dx + cr[1] * dw1dx + cr[2] * dw2dx) * 16 / A;
	dgx = (cg[0] * dw0dx + cg[1] * dw1dx + cg[2] * dw2dx) * 16 / A;
	dbx = (cb[0] * dw0dx + cb[1] * dw1dx + cb[2] * dw2dx) * 16 / A;
	dax = (ca[0] * dw0dx + ca[1] * dw1dx + ca[2] * dw2dx) * 16 / A;
	duy = (ur[0] * dw0dy + ur[1] * dw1dy + ur[2] * dw2dy) * 16 / A;
	dvy = (vr[0] * dw0dy + vr[1] * dw1dy + vr[2] * dw2dy) * 16 / A;
	dry = (cr[0] * dw0dy + cr[1] * dw1dy + cr[2] * dw2dy) * 16 / A;
	dgy = (cg[0] * dw0dy + cg[1] * dw1dy + cg[2] * dw2dy) * 16 / A;
	dby = (cb[0] * dw0dy + cb[1] * dw1dy + cb[2] * dw2dy) * 16 / A;
	day = (ca[0] * dw0dy + ca[1] * dw1dy + ca[2] * dw2dy) * 16 / A;

	flat = cr[0] == cr[1] && cr[1] == cr[2] &&
	       cg[0] == cg[1] && cg[1] == cg[2] &&
	       cb[0] == cb[1] && cb[1] == cb[2] &&
	       ca[0] == ca[1] && ca[1] == ca[2];

	{
		int32_t xq = minx * 16 + 8, yq = miny * 16 + 8;
		int32_t w0r = (x2 - x1) * (yq - y1) - (y2 - y1) * (xq - x1);
		int32_t w1r = (x0 - x2) * (yq - y2) - (y0 - y2) * (xq - x2);
		int32_t w2r = (x1 - x0) * (yq - y0) - (y1 - y0) * (xq - x0);
		int64_t ur_r = (ur[0] * w0r + ur[1] * w1r + ur[2] * w2r) / A;
		int64_t vr_r = (vr[0] * w0r + vr[1] * w1r + vr[2] * w2r) / A;
		int64_t cr_r = (cr[0] * w0r + cr[1] * w1r + cr[2] * w2r) / A;
		int64_t cg_r = (cg[0] * w0r + cg[1] * w1r + cg[2] * w2r) / A;
		int64_t cb_r = (cb[0] * w0r + cb[1] * w1r + cb[2] * w2r) / A;
		int64_t ca_r = (ca[0] * w0r + ca[1] * w1r + ca[2] * w2r) / A;
		int y;

		for (y = miny; y <= maxy; y++) {
			int32_t w0 = w0r, w1 = w1r, w2 = w2r;
			int64_t u = ur_r, v = vr_r;
			int64_t cc0 = cr_r, cc1 = cg_r, cc2 = cb_r, cca = ca_r;
			int x;

			for (x = minx; x <= maxx; x++) {
				if (w0 >= 0 && w1 >= 0 && w2 >= 0) {
					int r, g, b, a;

					if (flat) {
						r = (int)(cr[0] >> 8);
						g = (int)(cg[0] >> 8);
						b = (int)(cb[0] >> 8);
						a = (int)(ca[0] >> 8);
					} else {
						r = (int)(cc0 >> 8);
						g = (int)(cc1 >> 8);
						b = (int)(cc2 >> 8);
						a = (int)(cca >> 8);
					}
					if (textured && bound) {
						int tx = (int)((u * bound->w) >> 16);
						int ty = (int)((v * bound->h) >> 16);
						uint32_t tp;

						if (tx < 0) tx = 0;
						if (ty < 0) ty = 0;
						if (tx >= bound->w) tx = bound->w - 1;
						if (ty >= bound->h) ty = bound->h - 1;
						tp = bound->px[ty * bound->w + tx];
						r = r * (int)(tp & 0xff) / 255;
						g = g * (int)((tp >> 8) & 0xff) / 255;
						b = b * (int)((tp >> 16) & 0xff) / 255;
						a = a * (int)((tp >> 24) & 0xff) / 255;
					}
					put_px(x, y, r, g, b, a);
				}
				w0 += dw0dx * 16;
				w1 += dw1dx * 16;
				w2 += dw2dx * 16;
				u += dux; v += dvx;
				cc0 += drx; cc1 += dgx; cc2 += dbx; cca += dax;
			}
			w0r += dw0dy * 16;
			w1r += dw1dy * 16;
			w2r += dw2dy * 16;
			ur_r += duy; vr_r += dvy;
			cr_r += dry; cg_r += dgy; cb_r += dby; ca_r += day;
		}
	}
}

/* ---- the GL entry points glasshome uses ---------------------------------- */

void glGenTextures(GLsizei n, GLuint *ids)
{
	for (GLsizei i = 0; i < n; i++)
		ids[i] = ++ntex;
}

struct rtex *ensure(GLuint id);

void glBindTexture(GLenum target, GLuint id)
{
	(void)target;
	bound = id ? ensure(id) : NULL;
}

struct rtex *ensure(GLuint id)
{
	for (int i = 0; i < MAXTEX; i++) {
		if (tex[i].id == id)
			return &tex[i];
		if (!tex[i].id) {
			tex[i].id = id;
			return &tex[i];
		}
	}
	return NULL;
}

void glTexImage2D(GLenum target, GLint level, GLint ifmt, GLsizei w,
		  GLsizei h, GLint border, GLenum fmt, GLenum type,
		  const void *data)
{
	struct rtex *t = bound;

	(void)type;
	if (!t)
		return;
	if (t->w != w || t->h != h) {
		free(t->px);
		t->px = calloc((size_t)w * h, 4);
		t->w = w;
		t->h = h;
	}
	if (data && t->px) {
		const unsigned char *s = data;

		for (int y = 0; y < h; y++)
			for (int x = 0; x < w; x++) {
				const unsigned char *sp = s + ((size_t)y * w + x) * 4;

				t->px[y * w + x] = (uint32_t)sp[0] |
					((uint32_t)sp[1] << 8) |
					((uint32_t)sp[2] << 16) |
					((uint32_t)sp[3] << 24);
			}
	}
	bound = t;
}

void glTexParameteri(GLenum target, GLenum pname, GLint param)
{
	(void)target; (void)pname; (void)param;
}

void glPixelStorei(GLenum pname, GLint param) { (void)pname; (void)param; }
void glTexEnvi(GLenum target, GLenum pname, GLint param)
{ (void)target; (void)pname; (void)param; }
void glLineWidth(GLfloat w) { (void)w; }
void glFinish(void) {}
void glFlush(void) {}
GLenum glGetError(void) { return GL_NO_ERROR; }

void glEnable(GLenum cap)
{
	if (cap == GL_TEXTURE_2D) state |= ST_TEXTURE;
	else if (cap == GL_BLEND) state |= ST_BLEND;
	else if (cap == GL_SCISSOR_TEST) state |= ST_SCISSOR;
}

void glDisable(GLenum cap)
{
	if (cap == GL_TEXTURE_2D) state &= ~ST_TEXTURE;
	else if (cap == GL_BLEND) state &= ~ST_BLEND;
	else if (cap == GL_SCISSOR_TEST) {
		state &= ~ST_SCISSOR;
		scissor[0] = 0; scissor[1] = 0;
		scissor[2] = RW; scissor[3] = RH;
	}
}

void glBlendFunc(GLenum s, GLenum d) { blend_src = s; blend_dst = d; }

void glScissor(GLint x, GLint y, GLsizei w, GLsizei h)
{
	/* GL scissor is bottom-left; the rasteriser is top-down */
	scissor[0] = x;
	scissor[1] = RH - y - h;
	scissor[2] = w;
	scissor[3] = h;
	if (scissor[0] < 0) { scissor[2] += scissor[0]; scissor[0] = 0; }
	if (scissor[1] < 0) { scissor[3] += scissor[1]; scissor[1] = 0; }
	if (scissor[0] + scissor[2] > RW) scissor[2] = RW - scissor[0];
	if (scissor[1] + scissor[3] > RH) scissor[3] = RH - scissor[1];
	if (scissor[2] < 0) scissor[2] = 0;
	if (scissor[3] < 0) scissor[3] = 0;
}

void glClearColor(GLfloat r, GLfloat g, GLfloat b, GLfloat a)
{
	clear_color[0] = r; clear_color[1] = g;
	clear_color[2] = b; clear_color[3] = a;
}

void glClear(GLbitfield mask)
{
	uint16_t c;

	(void)mask;
	c = pack565((int)(clear_color[0] * 255),
		    (int)(clear_color[1] * 255),
		    (int)(clear_color[2] * 255));
	for (int y = 0; y < RH; y++)
		for (int x = 0; x < RW; x++)
			fb[y * RSTRIDE + x] = c;
}

void glViewport(GLint x, GLint y, GLsizei w, GLsizei h)
{ (void)x; (void)y; (void)w; (void)h; }
void glMatrixMode(GLenum m) { (void)m; }
void glLoadIdentity(void) {}
void glOrtho(GLdouble l, GLdouble r, GLdouble b, GLdouble t, GLdouble n,
	     GLdouble f)
{ (void)l; (void)r; (void)b; (void)t; (void)n; (void)f; }

void glEnableClientState(GLenum a)
{
	if (a == GL_VERTEX_ARRAY) arrays[0] = 1;
	else if (a == GL_COLOR_ARRAY) arrays[1] = 1;
	else if (a == GL_TEXTURE_COORD_ARRAY) arrays[2] = 1;
}

void glDisableClientState(GLenum a)
{
	if (a == GL_VERTEX_ARRAY) arrays[0] = 0;
	else if (a == GL_COLOR_ARRAY) arrays[1] = 0;
	else if (a == GL_TEXTURE_COORD_ARRAY) arrays[2] = 0;
}

void glVertexPointer(GLint size, GLenum type, GLsizei stride, const void *p)
{
	(void)size; (void)type;
	va_pos = p;
	vstride = stride ? stride / 4 : 2;
}

void glColorPointer(GLint size, GLenum type, GLsizei stride, const void *p)
{
	(void)size; (void)type;
	va_col = p;
	cstride = stride ? stride / 4 : 4;
}

void glTexCoordPointer(GLint size, GLenum type, GLsizei stride, const void *p)
{
	(void)size; (void)type;
	va_uv = p;
	tstride = stride ? stride / 4 : 2;
}

void glDrawArrays(GLenum mode, GLint first, GLsizei count)
{
	int textured = (state & ST_TEXTURE) && bound;

	if (mode == GL_TRIANGLES) {
		for (int i = 0; i + 2 < count; i += 3) {
			const float *p0 = va_pos + (size_t)(first + i) * vstride;
			const float *p1 = va_pos + (size_t)(first + i + 1) * vstride;
			const float *p2 = va_pos + (size_t)(first + i + 2) * vstride;
			static const float white[4] = { 1, 1, 1, 1 };
			const float *c0 = white, *c1 = white, *c2 = white;
			static const float uv0[2] = { 0, 0 };
			const float *t0 = uv0, *t1 = uv0, *t2 = uv0;

			if (arrays[1] && va_col) {
				c0 = va_col + (size_t)(first + i) * cstride;
				c1 = va_col + (size_t)(first + i + 1) * cstride;
				c2 = va_col + (size_t)(first + i + 2) * cstride;
			}
			if (textured && arrays[2] && va_uv) {
				t0 = va_uv + (size_t)(first + i) * tstride;
				t1 = va_uv + (size_t)(first + i + 1) * tstride;
				t2 = va_uv + (size_t)(first + i + 2) * tstride;
			}
			tri(p0, p1, p2, c0, c1, c2, t0, t1, t2, textured);
		}
	} else if (mode == GL_LINE_STRIP && arrays[1] && va_col) {
		for (int i = 0; i + 1 < count; i++) {
			const float *a = va_pos + (size_t)(first + i) * vstride;
			const float *b = va_pos + (size_t)(first + i + 1) * vstride;
			const float *ca = va_col + (size_t)(first + i) * cstride;
			int x0 = (int)(a[0] + 0.5f), y0 = (int)(a[1] + 0.5f);
			int x1 = (int)(b[0] + 0.5f), y1 = (int)(b[1] + 0.5f);
			int dx = abs(x1 - x0), dy = -abs(y1 - y0);
			int sx = x0 < x1 ? 1 : -1, sy = y0 < y1 ? 1 : -1;
			int err = dx + dy;
			int r = (int)(ca[0] * 255), g = (int)(ca[1] * 255);
			int bl = (int)(ca[2] * 255), al = (int)(ca[3] * 255);

			for (;;) {
				put_px(x0, y0, r, g, bl, al);
				if (x0 == x1 && y0 == y1)
					break;
				{
					int e2 = 2 * err;

					if (e2 >= dy) { err += dy; x0 += sx; }
					if (e2 <= dx) { err += dx; y0 += sy; }
				}
			}
		}
	}
}

void glReadPixels(GLint x, GLint y, GLsizei w, GLsizei h, GLenum fmt,
		  GLenum type, void *data)
{
	(void)fmt;
	if (type == GL_UNSIGNED_SHORT_5_6_5) {
		uint16_t *d = data;

		/* GL's readback is bottom-up */
		for (int row = 0; row < h; row++)
			for (int col = 0; col < w; col++) {
				int sx = x + col;
				int sy = RH - 1 - (y + row);

				if (sx < 0 || sx >= RW || sy < 0 || sy >= RH)
					d[row * w + col] = 0;
				else
					d[row * w + col] = fb[sy * RSTRIDE + sx];
			}
	}
}

/* ---- EGL: just enough to stand in for egl-a130 --------------------------- */

static EGLint egl_err;

EGLDisplay eglGetDisplay(EGLNativeDisplayType d) { (void)d; return (EGLDisplay)1; }
EGLBoolean eglInitialize(EGLDisplay d, EGLint *maj, EGLint *min)
{ (void)d; if (maj) *maj = 1; if (min) *min = 4; return EGL_TRUE; }
EGLint eglGetError(void) { EGLint e = egl_err; egl_err = EGL_SUCCESS; return e; }

EGLBoolean eglChooseConfig(EGLDisplay d, const EGLint *attr, EGLConfig *cfg,
			   EGLint n, EGLint *num)
{
	(void)d; (void)attr;
	if (cfg && n) cfg[0] = (EGLConfig)1;
	if (num) *num = 1;
	return EGL_TRUE;
}

EGLSurface eglCreateWindowSurface(EGLDisplay d, EGLConfig c,
				  EGLNativeWindowType w, const EGLint *attr)
{
	(void)d; (void)c; (void)w; (void)attr;
	return (EGLSurface)1;
}

EGLContext eglCreateContext(EGLDisplay d, EGLConfig c, EGLContext s,
			    const EGLint *attr)
{
	(void)d; (void)c; (void)s; (void)attr;
	return (EGLContext)1;
}

EGLBoolean eglMakeCurrent(EGLDisplay d, EGLSurface dr, EGLSurface rd,
			  EGLContext c)
{ (void)d; (void)dr; (void)rd; (void)c; return EGL_TRUE; }

EGLBoolean eglQuerySurface(EGLDisplay d, EGLSurface s, EGLint what, EGLint *v)
{
	(void)d; (void)s;
	*v = what == EGL_WIDTH ? RW : RH;
	return EGL_TRUE;
}

EGLBoolean eglSwapBuffers(EGLDisplay d, EGLSurface s)
{
	int x = 0, y = 0, w = RW, h = RH;

	(void)d; (void)s;
	if (dirty[2] > 0 && dirty[3] > 0) {
		x = dirty[0]; y = dirty[1];
		w = dirty[2]; h = dirty[3];
		if (x < 0) { w += x; x = 0; }
		if (y < 0) { h += y; y = 0; }
		if (x + w > RW) w = RW - x;
		if (y + h > RH) h = RH - y;
	}
	if (w <= 0 || h <= 0)
		return EGL_TRUE;
	if (fb_fd >= 0 && !no_flush) {
		struct msmfb_flush f;

		f.ptr = (uint32_t)(uintptr_t)fb;
		f.pitch = RSTRIDE * 2;
		f.x = x; f.y = y;
		f.w = w; f.h = h;
		if (ioctl(fb_fd, MSMFB_FLUSH, &f) == 0)
			return EGL_TRUE;
		no_flush = 1;
	}
	if (fbm) {
		for (int row = 0; row < h; row++)
			memcpy(fbm + (size_t)(y + row) * RSTRIDE * 2 + x * 2,
			       fb + (size_t)(y + row) * RSTRIDE + x,
			       (size_t)w * 2);
		fbvar.yoffset = 0;
		fbvar.xoffset = 0;
		ioctl(fb_fd, FBIOPAN_DISPLAY, &fbvar);
	}
	return EGL_TRUE;
}

void egl_a130_set_rect(int x, int y, int w, int h)
{
	dirty[0] = x; dirty[1] = y; dirty[2] = w; dirty[3] = h;
}

/* ---- framebuffer setup --------------------------------------------------- */

__attribute__((constructor)) static void rawfb_init(void)
{
	const char *path = getenv("RAWFB_PATH");
	const char *dev = getenv("RAWFB_DEV");

	if (!dev)
		dev = "/dev/fb0";
	if (path) {
		fb_fd = open(path, O_RDWR | O_CREAT, 0644);
		if (fb_fd >= 0) {
			fb_bytes = (size_t)RSTRIDE * RH * 2;
			if (ftruncate(fb_fd, fb_bytes) == 0)
				fbm = mmap(NULL, fb_bytes, PROT_READ | PROT_WRITE,
					   MAP_SHARED, fb_fd, 0);
		}
	} else {
		fb_fd = open(dev, O_RDWR);
		if (fb_fd >= 0) {
			if (ioctl(fb_fd, FBIOGET_VSCREENINFO, &fbvar) == 0) {
				struct fb_fix_screeninfo fix;

				if (ioctl(fb_fd, FBIOGET_FSCREENINFO, &fix) == 0)
					fbm = mmap(NULL, fix.smem_len,
						   PROT_READ | PROT_WRITE,
						   MAP_SHARED, fb_fd, 0);
			}
		}
	}
	if (fbm == MAP_FAILED)
		fbm = NULL;
	fb = calloc((size_t)RSTRIDE * RH, 2);
	if (!fb) {
		fprintf(stderr, "rawfb: no memory\n");
		exit(1);
	}
	if (getenv("RAWFB_DEBUG"))
		fprintf(stderr, "rawfb: %dx%d buf %p fbm %p fd %d\n", RW, RH,
			(void *)fb, (void *)fbm, fb_fd);
}
