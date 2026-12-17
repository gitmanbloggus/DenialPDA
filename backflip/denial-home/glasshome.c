/* glasshome — a Denial-style home screen for the Backflip (raw fbdev + a130 GLES1).
 *
 * Layout follows the reference: big light clock, date and charging pill,
 * glass app tiles, a right-edge volume pill and a gesture bar, over a dark
 * glassy wallpaper.  The glass panels use the hgl-glass mesh trick: the
 * wallpaper texture is sampled with a normal-dependent offset on the bevel
 * and a rim pass adds the light.  No shaders, no KMS: egl-a130 presents to
 * /dev/fb0 through the adreno130 kernel driver.
 *
 * Ported from Denial (plugins/denial_desktop and packages/denial_flutter_sdk):
 * .desktop parsing and Exec field codes, paged home with app drawer and page
 * dots, grouped notifications with swipe dismissal and low-battery alerts,
 * mobile quick-settings actions, lock screen, System sheet and power menu.
 *
 * Build: see build.sh.  Run: A130_UCODE=ucode.bin ./glasshome
 */
#include <EGL/egl.h>
#include <GL/gl.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <linux/input.h>
#include <linux/kd.h>
#include <poll.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <sound/asound.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define STB_TRUETYPE_IMPLEMENTATION
#include "stb_truetype.h"
#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"

extern void egl_a130_set_rect(int x, int y, int w, int h);

#define W 320
#define H 480
#define TEX 512

/* Constants ported from Denial's mobile shell:
 * plugins/denial_desktop/lib/src/widgets/mobile_ui_metrics.dart
 * plugins/denial_desktop/lib/src/widgets/shade/shade_reference_geometry.dart */
#define DENIAL_REFERENCE_SHORT_SIDE (1220.0 / 3.0)
#define DENIAL_SHEET_DARKNESS 0.55f
#define DENIAL_MAX_APPS 48

#define MAX_NOTIF_LAYOUT 8
struct NotifLayout {
	float x, y, w, h;
	int notif_id;
	int group_index;
	int group_count;
	int standalone;
	char group[64];
};

/* ---- tiny mesh ---------------------------------------------------------- */

typedef struct {
	float x, y, u, v;
	float r, g, b, a;
} Vtx;

typedef struct {
	Vtx v[16384];
	int n;
} Mesh;

static void m_reset(Mesh *m) { m->n = 0; }

static void m_push(Mesh *m, float x, float y, float u, float v,
		   float r, float g, float b, float a)
{
	if (m->n >= (int)(sizeof(m->v) / sizeof(m->v[0])))
		return;
	m->v[m->n++] = (Vtx){ x, y, u, v, r, g, b, a };
}

static void m_tri(Mesh *m, float x0, float y0, float u0, float v0,
		  float x1, float y1, float u1, float v1,
		  float x2, float y2, float u2, float v2,
		  float r, float g, float b, float a)
{
	m_push(m, x0, y0, u0, v0, r, g, b, a);
	m_push(m, x1, y1, u1, v1, r, g, b, a);
	m_push(m, x2, y2, u2, v2, r, g, b, a);
}


/* Panels draw the same shapes over and over; the a130 spends real time
 * per draw call, so panel content is appended to three meshes (glass,
 * additive rim, solid) and submitted once each. */
static Mesh b_glass, b_rim, b_solid;
static int batching;
static GLuint b_tex;

static void m_draw(Mesh *m, GLenum mode, int textured);

static void batch_begin(GLuint tex)
{
	m_reset(&b_glass);
	m_reset(&b_rim);
	m_reset(&b_solid);
	b_tex = tex;
	batching = getenv("A130_NOBATCH") ? 0 : 1;
}

static void batch_flush(void)
{
	if (!batching)
		return;
	batching = 0;
	if (b_glass.n) {
		glEnable(GL_BLEND);
		glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
		glBindTexture(GL_TEXTURE_2D, b_tex);
		glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
		glEnable(GL_TEXTURE_2D);
		m_draw(&b_glass, GL_TRIANGLES, 1);
		glDisable(GL_TEXTURE_2D);
	}
	if (b_rim.n) {
		glEnable(GL_BLEND);
		glBlendFunc(GL_ONE, GL_ONE);
		m_draw(&b_rim, GL_TRIANGLES, 0);
		glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
	}
	if (b_solid.n) {
		glDisable(GL_TEXTURE_2D);
		m_draw(&b_solid, GL_TRIANGLES, 0);
	}
}
static void m_draw(Mesh *m, GLenum mode, int textured)
{
	if (!m->n)
		return;
	glEnableClientState(GL_VERTEX_ARRAY);
	glEnableClientState(GL_COLOR_ARRAY);
	glVertexPointer(2, GL_FLOAT, sizeof(Vtx), &m->v[0].x);
	glColorPointer(4, GL_FLOAT, sizeof(Vtx), &m->v[0].r);
	if (textured) {
		glEnableClientState(GL_TEXTURE_COORD_ARRAY);
		glTexCoordPointer(2, GL_FLOAT, sizeof(Vtx), &m->v[0].u);
	}
	glDrawArrays(mode, 0, m->n);
	if (textured) {
		glDisableClientState(GL_TEXTURE_COORD_ARRAY);
	}
	glDisableClientState(GL_COLOR_ARRAY);
	glDisableClientState(GL_VERTEX_ARRAY);
}

/* ---- fonts -------------------------------------------------------------- */

typedef struct {
	unsigned char *data;
	stbtt_fontinfo info;
	float scale;
} Font;



static Font f_light, f_ui, f_mono;
static int no_text;

static unsigned char *slurp(const char *path, long *len)
{
	FILE *f = fopen(path, "rb");
	unsigned char *b;
	long n;

	if (!f)
		return NULL;
	fseek(f, 0, SEEK_END);
	n = ftell(f);
	rewind(f);
	b = malloc(n);
	if (!b || fread(b, 1, n, f) != (size_t)n) {
		free(b);
		fclose(f);
		return NULL;
	}
	fclose(f);
	*len = n;
	return b;
}

static int font_load(Font *f, const char *path)
{
	long n;

	f->data = slurp(path, &n);
	if (!f->data) {
		fprintf(stderr, "glasshome: cannot read font %s\n", path);
		return -1;
	}
	if (!stbtt_InitFont(&f->info, f->data, 0)) {
		fprintf(stderr, "glasshome: bad font %s\n", path);
		return -1;
	}
	return 0;
}

static float font_scale(Font *f, int px)
{
	return stbtt_ScaleForPixelHeight(&f->info, px);
}

static float font_ascent(Font *f, int px)
{
	int a, d, g;

	stbtt_GetFontVMetrics(&f->info, &a, &d, &g);
	return a * font_scale(f, px);
}

typedef struct {
	int set;
	int w, h, xo, yo, adv;
	float u, v;
} AGlyph;

typedef struct {
	GLuint tex;
	Font *font;
	int px, cw, ch, cols, tw, th;
	AGlyph g[128];
} Atlas;

static Atlas atl_ui9, atl_ui8, atl_ui16, atl_light54, atl_mono12;

static void atlas_build(Atlas *a, Font *f, int px, int cw, int ch, int cols,
			int tw, int th, const char *chars)
{
	unsigned char *img = calloc((size_t)tw * th * 4, 1);
	float sc = font_scale(f, px);
	int n = 0;

	fprintf(stderr, "atlas px=%d\n", px);

	memset(a, 0, sizeof(*a));
	a->font = f; a->px = px; a->cw = cw; a->ch = ch;
	a->cols = cols; a->tw = tw; a->th = th;
	for (const char *p = chars; *p; p++) {
		int cp = (unsigned char)*p;
		int w, h, xo, yo, adv, lsb;
		unsigned char *bmp;

		if (cp >= 128 || a->g[cp].set)
			continue;
		bmp = stbtt_GetCodepointBitmap(&f->info, sc, sc, cp,
					       &w, &h, &xo, &yo);
		stbtt_GetCodepointHMetrics(&f->info, cp, &adv, &lsb);
		int col = n % cols, row = n / cols;

		if (w <= cw && h <= ch && row * ch + h <= th) {
			for (int y = 0; y < h; y++) {
				unsigned char *d = img + ((row * ch + y) * tw + col * cw) * 4;
				unsigned char *srow = bmp + y * w;
				for (int x = 0; x < w; x++) {
					d[x * 4 + 0] = 255;
					d[x * 4 + 1] = 255;
					d[x * 4 + 2] = 255;
					d[x * 4 + 3] = srow[x];
				}
			}
			a->g[cp].set = 1;
			a->g[cp].w = w; a->g[cp].h = h;
			a->g[cp].xo = xo; a->g[cp].yo = yo;
			a->g[cp].adv = (int)(adv * sc + 0.5f);
			a->g[cp].u = (col * cw) / (float)tw;
			a->g[cp].v = (row * ch) / (float)th;
		}
		free(bmp);
		n++;
	}
	glGenTextures(1, &a->tex);
	glBindTexture(GL_TEXTURE_2D, a->tex);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, tw, th, 0, GL_RGBA,
		     GL_UNSIGNED_BYTE, img);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	free(img);
	fprintf(stderr, "atlas px=%d done\n", px);
}

static void atlas_build_all(void)
{
	char all[96];

	if (no_text)
		return;

	for (int i = 0; i < 95; i++)
		all[i] = 32 + i;
	all[95] = 0;
	atlas_build(&atl_ui9, &f_ui, 9, 16, 24, 16, 256, 256, all);
	atlas_build(&atl_ui8, &f_ui, 8, 14, 20, 16, 256, 256, all);
	atlas_build(&atl_ui16, &f_ui, 16, 20, 28, 12, 256, 256, all);
	atlas_build(&atl_light54, &f_light, 54, 44, 64, 5, 256, 256,
		    "0123456789:");
	atlas_build(&atl_mono12, &f_mono, 12, 16, 24, 16, 256, 256, all);
}

static Atlas *atlas_for(Font *f, int px)
{
	if (f == &f_light)
		return &atl_light54;
	if (f == &f_mono)
		return &atl_mono12;
	if (px <= 8)
		return &atl_ui8;
	if (px >= 13)
		return &atl_ui16;
	return &atl_ui9;
}

/* ---- CPU text layer ----------------------------------------------------- */

static unsigned char *tpx;
static int ndraws;
static unsigned tdraw_hash;
static GLuint ttex;
static float text_alpha = 1.0f;
static float text_y_offset;
/* the volume pill is a HUD: it appears when the level changes and fades */
static float vol_hud_a;
static double vol_hud_until;
static GLuint glass_bg_tex;
static float glass_bg_scale = 512.0f;
static GLuint blurtex;
static int panel_blur_ready;
static int panel_blur_dirty = 1;
#define BTEX 256
static unsigned char panel_blur_pixels[TEX * TEX * 4];

typedef struct {
	Font *f;
	int px, cp;
	unsigned char *bmp;
	int w, h, xo, yo, adv;
} CGlyph;

static CGlyph cg[512];
static int ncg;

static CGlyph *cg_get(Font *f, int px, int cp)
{
	float sc = font_scale(f, px);
	int w, h, xo, yo, adv, lsb;

	for (int i = 0; i < ncg; i++)
		if (cg[i].f == f && cg[i].px == px && cg[i].cp == cp)
			return &cg[i];
	if (ncg >= (int)(sizeof(cg) / sizeof(cg[0])))
		ncg = 0;
	CGlyph *g = &cg[ncg++];
	memset(g, 0, sizeof(*g));
	g->f = f; g->px = px; g->cp = cp;
	g->bmp = stbtt_GetCodepointBitmap(&f->info, sc, sc, cp, &w, &h, &xo, &yo);
	stbtt_GetCodepointHMetrics(&f->info, cp, &adv, &lsb);
	g->w = w; g->h = h; g->xo = xo; g->yo = yo;
	g->adv = (int)(adv * sc + 0.5f);
	return g;
}

static void text_layer_init(void)
{
	int err;

	tpx = calloc(512 * 512, 4);
	glGenTextures(1, &ttex);
	glBindTexture(GL_TEXTURE_2D, ttex);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 512, 512, 0, GL_RGBA,
		     GL_UNSIGNED_BYTE, tpx);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	err = glGetError();
	if (getenv("A130_TDBG"))
		fprintf(stderr, "text init: tex=%u err=0x%x\n", ttex, err);
}

static int tbx0, tbx1, tby0, tby1;

static void text_layer_begin(void)
{
	ndraws = 0;
	tdraw_hash = 2166136261u;
}

static void text_px(int x, int y, float r, float g, float b, float a)
{
	unsigned char *d;
	float da, oa;

	if (x < 0 || x >= 512 || y < 0 || y >= 512 || a <= 0.001f)
		return;
	if (x < tbx0) tbx0 = x;
	if (x > tbx1) tbx1 = x;
	if (y < tby0) tby0 = y;
	if (y > tby1) tby1 = y;
	d = &tpx[(y * 512 + x) * 4];
	da = d[3] / 255.0f;
	oa = a + da * (1.0f - a);
	if (oa <= 0.001f)
		return;
	d[0] = (unsigned char)(255 * (r * a + (d[0] / 255.0f) * da * (1 - a)) / oa);
	d[1] = (unsigned char)(255 * (g * a + (d[1] / 255.0f) * da * (1 - a)) / oa);
	d[2] = (unsigned char)(255 * (b * a + (d[2] / 255.0f) * da * (1 - a)) / oa);
	d[3] = (unsigned char)(255 * oa);
}

/* x is the left edge; baseline is the text baseline; align 1 = centre */
#define TMAX 80
typedef struct {
	Font *f;
	int px;
	float x, baseline;
	float r, g, b, a;
	unsigned char align, shadow;
	char s[32];
} TDraw;

static TDraw tdraws[TMAX];

/* UTF-8 decode so ported Denial strings such as the notification group's
 * middle dot render through cg_get, which takes Unicode code points. */
static const char *utf8_next(const char *p, int *cp)
{
	const unsigned char *s = (const unsigned char *)p;

	if (s[0] < 0x80) {
		*cp = s[0];
		return p + 1;
	}
	if ((s[0] & 0xe0) == 0xc0 && (s[1] & 0xc0) == 0x80) {
		*cp = ((s[0] & 0x1f) << 6) | (s[1] & 0x3f);
		return p + 2;
	}
	if ((s[0] & 0xf0) == 0xe0 && (s[1] & 0xc0) == 0x80 &&
	    (s[2] & 0xc0) == 0x80) {
		*cp = ((s[0] & 0x0f) << 12) | ((s[1] & 0x3f) << 6) |
		      (s[2] & 0x3f);
		return p + 3;
	}
	if ((s[0] & 0xf8) == 0xf0 && (s[1] & 0xc0) == 0x80 &&
	    (s[2] & 0xc0) == 0x80 && (s[3] & 0xc0) == 0x80) {
		*cp = ((s[0] & 0x07) << 18) | ((s[1] & 0x3f) << 12) |
		      ((s[2] & 0x3f) << 6) | (s[3] & 0x3f);
		return p + 4;
	}
	*cp = s[0];
	return p + 1;
}

static void text_render(const TDraw *d)
{
	float width = 0, cx;
	CGlyph *gl;

	for (const char *p = d->s; *p;) {
		int cp;

		p = utf8_next(p, &cp);
		gl = cg_get(d->f, d->px, cp);
		width += gl->adv;
	}
	if (d->align)
		width = -width / 2;
	else
		width = 0;

	for (int pass = d->shadow ? 0 : 1; pass < 2; pass++) {
		float ox = pass ? 0 : 1, oy = pass ? 0 : 1;
		float cr = pass ? d->r : 0, cg2 = pass ? d->g : 0;
		float cb = pass ? d->b : 0;
		float ca = pass ? d->a : d->a * 0.55f;

		cx = d->x + width;
		for (const char *p = d->s; *p;) {
			int cp;

			p = utf8_next(p, &cp);
			gl = cg_get(d->f, d->px, cp);
			if (gl->w > 0 && gl->h > 0) {
				float gx = cx + gl->xo + ox;
				float gy = d->baseline + gl->yo + oy;

				for (int yy = 0; yy < gl->h; yy++) {
					for (int xx = 0; xx < gl->w; xx++) {
						unsigned char av =
							gl->bmp[yy * gl->w + xx];

						if (av)
							text_px((int)gx + xx,
								(int)gy + yy,
								cr, cg2, cb,
								ca * av / 255.0f);
					}
				}
			}
			cx += gl->adv;
		}
	}
}

/* record instead of rasterizing, so identical frames skip all the work */
static void text_draw(Font *f, int px, float x, float baseline, const char *s,
		      float r, float g, float b, float a, int align,
		      int shadow)
{
	unsigned h = tdraw_hash;
	TDraw *d;

	if (no_text || ndraws >= TMAX)
		return;
	d = &tdraws[ndraws++];
	d->f = f;
	d->px = px;
	d->x = x;
	d->baseline = baseline + text_y_offset;
	d->r = r;
	d->g = g;
	d->b = b;
	d->a = a * text_alpha;
	d->align = align;
	d->shadow = shadow;
	snprintf(d->s, sizeof(d->s), "%s", s);

	h = (h ^ (unsigned)px) * 16777619u;
	h = (h ^ (unsigned)(int)(x * 4)) * 16777619u;
	h = (h ^ (unsigned)(int)(baseline * 4)) * 16777619u;
	h = (h ^ (unsigned)(int)(d->a * 255)) * 16777619u;
	h = (h ^ ((unsigned)(int)(r * 255) << 16 |
		  (unsigned)(int)(g * 255) << 8 |
		  (unsigned)(int)(b * 255))) * 16777619u;
	h = (h ^ (unsigned)(align | shadow << 1)) * 16777619u;
	for (const char *p = d->s; *p; p++)
		h = (h ^ (unsigned char)*p) * 16777619u;
	tdraw_hash = h;
}

static float text_width(Font *f, int px, const char *s)
{
	float w = 0;

	for (const char *p = s; *p;) {
		int cp;

		p = utf8_next(p, &cp);
		w += cg_get(f, px, cp)->adv;
	}
	return w;
}

static void text_layer_end(void)
{
	static Mesh m;
	static unsigned last_hash;
	static int last_valid;

	if (no_text || !tpx)
		return;
	if (ndraws == 0)
		return;
	if (tdraw_hash != last_hash || !last_valid) {
		memset(tpx, 0, 512 * 512 * 4);
		tbx0 = 512; tbx1 = -1; tby0 = 512; tby1 = -1;
		for (int i = 0; i < ndraws; i++)
			text_render(&tdraws[i]);
		glBindTexture(GL_TEXTURE_2D, ttex);
		glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 512, 512, 0, GL_RGBA,
			     GL_UNSIGNED_BYTE, tpx);
		last_hash = tdraw_hash;
		last_valid = 1;
		if (getenv("A130_TDDMP")) {
			static int dumped;
			if (!dumped) {
				FILE *f = fopen("/tmp/tlayer.raw", "wb");
				if (f) { fwrite(tpx, 1, 512 * 512 * 4, f); fclose(f); }
				dumped = 1;
			}
		}
	}
	m_reset(&m);
	if (tbx1 >= tbx0 && tby1 >= tby0) {
		float x0 = tbx0, y0 = tby0;
		float x1 = tbx1 + 1.0f, y1 = tby1 + 1.0f;

		if (x1 > W) x1 = W;
		if (y1 > H) y1 = H;
		m_tri(&m, x0, y0, x0 / 512.0f, y0 / 512.0f,
		      x1, y0, x1 / 512.0f, y0 / 512.0f,
		      x1, y1, x1 / 512.0f, y1 / 512.0f, 1, 1, 1, 1);
		m_tri(&m, x0, y0, x0 / 512.0f, y0 / 512.0f,
		      x1, y1, x1 / 512.0f, y1 / 512.0f,
		      x0, y1, x0 / 512.0f, y1 / 512.0f, 1, 1, 1, 1);
	} else {
		return;
	}
	glBindTexture(GL_TEXTURE_2D, ttex);
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
	glEnable(GL_TEXTURE_2D);
	glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
	m_draw(&m, GL_TRIANGLES, 1);
	glDisable(GL_TEXTURE_2D);
}


/* ---- real background blur of the home screen --------------------------- */

#define BW 128
#define BH 192

static void box_blur(unsigned char *dst, const unsigned char *src, int w, int h)
{
	for (int y = 0; y < h; y++) {
		for (int x = 0; x < w; x++) {
			int r = 0, g = 0, b = 0, n = 0;

			for (int dy = -2; dy <= 2; dy++) {
				for (int dx = -2; dx <= 2; dx++) {
					int xx = x + dx, yy = y + dy;
					const unsigned char *p;

					if (xx < 0) xx = 0;
					if (xx >= w) xx = w - 1;
					if (yy < 0) yy = 0;
					if (yy >= h) yy = h - 1;
					p = &src[(yy * w + xx) * 4];
					r += p[0]; g += p[1]; b += p[2]; n++;
				}
			}
			{
				unsigned char *d = &dst[(y * w + x) * 4];

				d[0] = r / n; d[1] = g / n; d[2] = b / n; d[3] = 255;
			}
		}
	}
}

static void panel_blur_capture(void)
{
	static unsigned short src[W * H];
	static unsigned char a[BW * BH * 4];
	static unsigned char b[BW * BH * 4];

	/* the a130 readback hands back its native RGB565 whatever the
	 * requested format, so ask for 565 and decode it here */
	glFinish();
	glPixelStorei(GL_PACK_ALIGNMENT, 2);
	glReadPixels(0, 0, W, H, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, src);

	/* downsample and flip the bottom-up GL read into a top-down 128x192 */
	for (int y = 0; y < BH; y++) {
		for (int x = 0; x < BW; x++) {
			int x0 = x * W / BW, x1 = (x + 1) * W / BW;
			int y0 = y * H / BH, y1 = (y + 1) * H / BH;
			int r = 0, g = 0, bl = 0, n = 0;
			unsigned char *d = &a[(y * BW + x) * 4];

			for (int yy = y0; yy < y1; yy++) {
				for (int xx = x0; xx < x1; xx++) {
					unsigned v = src[(H - 1 - yy) * W + xx];

					r += (v >> 11) & 31;
					g += (v >> 5) & 63;
					bl += v & 31;
					n++;
				}
			}
			d[0] = r * 255 / (n * 31);
			d[1] = g * 255 / (n * 63);
			d[2] = bl * 255 / (n * 31);
			d[3] = 255;
		}
	}
	box_blur(b, a, BW, BH);
	box_blur(a, b, BW, BH);
	if (getenv("A130_TDBG")) {
		unsigned long sum = 0;

		for (int i = 0; i < BW * BH * 4; i += 4)
			sum += a[i] + a[i + 1] + a[i + 2];
		fprintf(stderr, "blur: %dx%d sum=%lu\n", BW, BH, sum);
	}

	/* laid out like the wallpaper texture: the screen in the top-left
	 * of a 512x512 image, so the glass UVs (x / TEX) map 1:1 */
	memset(panel_blur_pixels, 0, sizeof(panel_blur_pixels));
	for (int y = 0; y < H; y++) {
		for (int x = 0; x < W; x++) {
			int sx = x * BW / W, sy = y * BH / H;
			const unsigned char *p = &a[(sy * BW + sx) * 4];
			unsigned char *d = &panel_blur_pixels[(y * TEX + x) * 4];

			/* the panel's dimming is baked in here, so drawing
			 * the panel needs no extra full-screen pass */
			d[0] = p[0] * 0.66f;
			d[1] = p[1] * 0.66f;
			d[2] = p[2] * 0.66f;
			d[3] = 255;
		}
	}
	panel_blur_ready = 1;
}

static void panel_blur_upload(void)
{
	if (!blurtex) {
		glGenTextures(1, &blurtex);
		glBindTexture(GL_TEXTURE_2D, blurtex);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	}
	glBindTexture(GL_TEXTURE_2D, blurtex);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, TEX, TEX, 0, GL_RGBA,
		     GL_UNSIGNED_BYTE, panel_blur_pixels);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
}

/* ---- small percentage texture (next to the volume bar) ------------------ */

static float vol;    /* defined with the rest of the volume state below */

#define PCTW 32
#define PCTH 32
static GLuint ptex;
static unsigned char pbuf[PCTW * PCTH * 4];
static int pct_last = -1;

static void pct_init(void)
{
	memset(pbuf, 0, sizeof(pbuf));
	glGenTextures(1, &ptex);
	glBindTexture(GL_TEXTURE_2D, ptex);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, PCTW, PCTH, 0, GL_RGBA,
		     GL_UNSIGNED_BYTE, pbuf);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	if (getenv("A130_TDBG"))
		fprintf(stderr, "pct init: tex=%u err=0x%x\n", ptex, glGetError());
}

static void pct_upload(int v)
{
	char str[8];
	float x, width = 0;
	int i;

	if (!ptex || v == pct_last)
		return;
	pct_last = v;
	memset(pbuf, 0, sizeof(pbuf));
	snprintf(str, sizeof(str), "%d", v);
	for (i = 0; str[i]; i++)
		width += cg_get(&f_ui, 9, (unsigned char)str[i])->adv;
	x = (PCTW - width) * 0.5f;
	for (i = 0; str[i]; i++) {
		CGlyph *g = cg_get(&f_ui, 9, (unsigned char)str[i]);

		if (g->w > 0 && g->h > 0) {
			for (int yy = 0; yy < g->h; yy++) {
				for (int xx = 0; xx < g->w; xx++) {
					int dx = (int)(x + g->xo + 0.5f) + xx;
					int dy = 18 + g->yo + yy;
					unsigned char av = g->bmp[yy * g->w + xx];
					unsigned char *d;
					float a, da, oa;

					if (!av || dx < 0 || dx >= PCTW ||
					    dy < 0 || dy >= PCTH)
						continue;
					d = &pbuf[(dy * PCTW + dx) * 4];
					a = av / 255.0f;
					da = d[3] / 255.0f;
					oa = a + da * (1 - a);
					d[0] = (unsigned char)(255 * (1.0f * a + (d[0] / 255.0f) * da * (1 - a)) / oa);
					d[1] = (unsigned char)(255 * (1.0f * a + (d[1] / 255.0f) * da * (1 - a)) / oa);
					d[2] = (unsigned char)(255 * (1.0f * a + (d[2] / 255.0f) * da * (1 - a)) / oa);
					d[3] = (unsigned char)(255 * oa);
				}
			}
		}
		x += g->adv;
	}
	glBindTexture(GL_TEXTURE_2D, ptex);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, PCTW, PCTH, 0, GL_RGBA,
		     GL_UNSIGNED_BYTE, pbuf);
}

static void pct_draw(void)
{
	static Mesh m;

	if (no_text || !ptex)
		return;
	pct_upload((int)(vol + 0.5f));
	m_reset(&m);
	m_tri(&m, 267, 231, 0, 0, 299, 231, 1, 0,
	      299, 263, 1, 1, 1, 1, 1, vol_hud_a);
	m_tri(&m, 267, 231, 0, 0, 299, 263, 1, 1,
	      267, 263, 0, 1, 1, 1, 1, vol_hud_a);
	glBindTexture(GL_TEXTURE_2D, ptex);
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
	glEnable(GL_TEXTURE_2D);
	m_draw(&m, GL_TRIANGLES, 1);
	glDisable(GL_TEXTURE_2D);
}

/* ---- wallpaper ---------------------------------------------------------- */

static GLuint wallpaper, wallpaper_blur;
static unsigned char *wp_pixels;

static int wallpaper_image(const char *root)
{
	char path[512];
	int w, h, ch;
	unsigned char *src = NULL;

	if (root) {
		snprintf(path, sizeof(path), "%s/wallpaper.png", root);
		src = stbi_load(path, &w, &h, &ch, 4);
	}
	if (!src) {
		src = stbi_load("/usr/share/cheip/wallpaper.png", &w, &h, &ch, 4);
	}
	if (!src)
		return -1;

	unsigned char *img = calloc(TEX * TEX, 4);
	float sc = fmaxf((float)W / w, (float)H / h);
	int cw = (int)(W / sc), chh = (int)(H / sc);
	int ox = (w - cw) / 2, oy = (h - chh) / 2;

	for (int y = 0; y < H; y++) {
		for (int x = 0; x < W; x++) {
			int sx = ox + x * cw / W;
			int sy = oy + y * chh / H;
			int si = (sy * w + sx) * 4;
			int di = (y * TEX + x) * 4;

			img[di + 0] = src[si + 0];
			img[di + 1] = src[si + 1];
			img[di + 2] = src[si + 2];
			img[di + 3] = 255;
		}
	}
	stbi_image_free(src);
	glGenTextures(1, &wallpaper);
	glBindTexture(GL_TEXTURE_2D, wallpaper);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, TEX, TEX, 0, GL_RGBA,
		     GL_UNSIGNED_BYTE, img);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	wp_pixels = img;
	return 0;
}

/* frosted glass layer: separable box blur of the wallpaper (R=5 at 320x480) */
static void blur_build(void)
{
	unsigned char *tmp, *b;
	int R = 3;

	if (!wp_pixels)
		return;
	tmp = calloc(TEX * TEX, 4);
	b = calloc(TEX * TEX, 4);
	if (!tmp || !b) {
		free(tmp); free(b);
		return;
	}
	for (int y = 0; y < H; y++) {
		for (int x = 0; x < W; x++) {
			int r = 0, g = 0, bl = 0, n = 0;
			for (int k = -R; k <= R; k++) {
				int xx = x + k;
				if (xx < 0) xx = 0;
				if (xx >= W) xx = W - 1;
				int i = (y * TEX + xx) * 4;
				r += wp_pixels[i]; g += wp_pixels[i + 1]; bl += wp_pixels[i + 2]; n++;
			}
			int o = (y * TEX + x) * 4;
			tmp[o] = r / n; tmp[o + 1] = g / n; tmp[o + 2] = bl / n; tmp[o + 3] = 255;
		}
	}
	for (int y = 0; y < H; y++) {
		for (int x = 0; x < W; x++) {
			int r = 0, g = 0, bl = 0, n = 0;
			for (int k = -R; k <= R; k++) {
				int yy = y + k;
				if (yy < 0) yy = 0;
				if (yy >= H) yy = H - 1;
				int i = (yy * TEX + x) * 4;
				r += tmp[i]; g += tmp[i + 1]; bl += tmp[i + 2]; n++;
			}
			int o = (y * TEX + x) * 4;
			b[o] = r / n; b[o + 1] = g / n; b[o + 2] = bl / n; b[o + 3] = 255;
		}
	}
	glGenTextures(1, &wallpaper_blur);
	glBindTexture(GL_TEXTURE_2D, wallpaper_blur);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, TEX, TEX, 0, GL_RGBA,
		     GL_UNSIGNED_BYTE, b);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	free(tmp);
	free(b);
	free(wp_pixels);
	wp_pixels = NULL;
}

static void wallpaper_build(const char *root)
{
	if (wallpaper_image(root)) {
		unsigned char *img = calloc(TEX * TEX, 4);

	for (int y = 0; y < H; y++) {
		for (int x = 0; x < W; x++) {
			float fx = x / (float)W, fy = y / (float)H;
			float r = 0.045f + 0.085f * fy + 0.035f * fx;
			float g = 0.025f + 0.035f * fy + 0.015f * fx;
			float b = 0.085f + 0.135f * fy + 0.055f * fx;
			float glow[5][5] = {
				{ 0.22f, 0.18f, 0.16f, 0.45f, 0.00f },
				{ 0.75f, 0.10f, 0.13f, 0.25f, 0.10f },
				{ 0.55f, 0.70f, 0.18f, 0.30f, 0.00f },
				{ 0.10f, 0.65f, 0.22f, 0.25f, 0.00f },
				{ 0.42f, 0.88f, 0.20f, 0.20f, 0.20f },
			};
			for (int i = 0; i < 5; i++) {
				float dx = (fx - glow[i][0]) * 1.4f;
				float dy = fy - glow[i][1];
				float d = dx * dx + dy * dy;
				float v = expf(-d / (2 * glow[i][4] * glow[i][4] +
						    0.004f)) * glow[i][3];
				r += v * (i == 1 ? 0.9f : 0.8f);
				g += v * (i == 2 ? 0.8f : 0.35f);
				b += v * (i == 0 ? 1.1f : 0.9f);
				if (i == 4) {
					r += v * 0.5f;
					g += v * 0.5f;
					b += v * 0.2f;
				}
			}
			float s = 0.5f + 0.5f * sinf(x * 0.055f + y * 0.021f);
			r += 0.012f * s;
			g += 0.010f * s;
			b += 0.020f * s;
			int o = (y * TEX + x) * 4;
			img[o + 0] = (unsigned char)(255 * (r < 0 ? 0 : r > 1 ? 1 : r));
			img[o + 1] = (unsigned char)(255 * (g < 0 ? 0 : g > 1 ? 1 : g));
			img[o + 2] = (unsigned char)(255 * (b < 0 ? 0 : b > 1 ? 1 : b));
			img[o + 3] = 255;
		}
	}
	glGenTextures(1, &wallpaper);
	glBindTexture(GL_TEXTURE_2D, wallpaper);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, TEX, TEX, 0, GL_RGBA,
		     GL_UNSIGNED_BYTE, img);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
		wp_pixels = img;
	}
	blur_build();
}

static void wallpaper_draw(void)
{
	static Mesh m;

	m_reset(&m);
	m_tri(&m, 0, 0, 0, 0, W, 0, W / (float)TEX, 0,
	      W, H, W / (float)TEX, H / (float)TEX, 1, 1, 1, 1);
	m_tri(&m, 0, 0, 0, 0, W, H, W / (float)TEX, H / (float)TEX,
	      0, H, 0, H / (float)TEX, 1, 1, 1, 1);
	glBindTexture(GL_TEXTURE_2D, wallpaper);
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
	glEnable(GL_TEXTURE_2D);
	m_draw(&m, GL_TRIANGLES, 1);
	glDisable(GL_TEXTURE_2D);
}

static void wallpaper_region(float x, float y, float w, float h)
{
	static Mesh m;
	float u0 = x / (float)TEX, v0 = y / (float)TEX;
	float u1 = (x + w) / (float)TEX, v1 = (y + h) / (float)TEX;

	m_reset(&m);
	m_tri(&m, x, y, u0, v0, x + w, y, u1, v0,
	      x + w, y + h, u1, v1, 1, 1, 1, 1);
	m_tri(&m, x, y, u0, v0, x + w, y + h, u1, v1,
	      x, y + h, u0, v1, 1, 1, 1, 1);
	glBindTexture(GL_TEXTURE_2D, wallpaper);
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
	glEnable(GL_TEXTURE_2D);
	m_draw(&m, GL_TRIANGLES, 1);
	glDisable(GL_TEXTURE_2D);
}

/* ---- rounded rectangles / glass ---------------------------------------- */

typedef struct {
	float x, y, nx, ny;
} RP;

static void rp_arc(RP *out, int *n, float cx, float cy, float r,
		   float a0, float a1, int steps)
{
	for (int i = 0; i <= steps; i++) {
		float a = a0 + (a1 - a0) * i / steps;
		float co = cosf(a), si = sinf(a);

		out[*n] = (RP){ cx + co * r, cy + si * r, co, si };
		(*n)++;
	}
}

static void rp_edge(RP *out, int *n, float x0, float y0, float x1, float y1,
		    float nx, float ny, int steps)
{
	for (int i = 0; i <= steps; i++) {
		float t = i / (float)steps;

		out[*n] = (RP){ x0 + (x1 - x0) * t, y0 + (y1 - y0) * t, nx, ny };
		(*n)++;
	}
}

/* rounded-rect perimeter, clockwise in UI (y-down) coordinates */
static int rp_build(float x, float y, float w, float h, float r, RP *out)
{
	int n = 0;
	const int E = 2, C = 3;
	float x1 = x + w, y1 = y + h;

	rp_edge(out, &n, x + r, y, x1 - r, y, 0, -1, E);
	rp_arc(out, &n, x1 - r, y + r, r, -M_PI / 2, 0, C);
	rp_edge(out, &n, x1, y + r, x1, y1 - r, 1, 0, E);
	rp_arc(out, &n, x1 - r, y1 - r, r, 0, M_PI / 2, C);
	rp_edge(out, &n, x1 - r, y1, x + r, y1, 0, 1, E);
	rp_arc(out, &n, x + r, y1 - r, r, M_PI / 2, M_PI, C);
	rp_edge(out, &n, x, y1 - r, x, y + r, -1, 0, E);
	rp_arc(out, &n, x + r, y + r, r, M_PI, 3 * M_PI / 2, C);
	return n;
}

static void solid_round(float x, float y, float w, float h, float r,
			float cr, float cg, float cb, float ca)
{
	RP p[128];
	static Mesh m;
	Mesh *out = batching ? &b_solid : &m;
	int n = rp_build(x, y, w, h, r, p);

	if (!batching)
		m_reset(out);
	for (int i = 0; i < n; i++) {
		int j = (i + 1) % n;

		m_tri(out, x + w / 2, y + h / 2, 0, 0,
		      p[i].x, p[i].y, 0, 0, p[j].x, p[j].y, 0, 0,
		      cr, cg, cb, ca);
	}
	if (batching)
		return;
	glDisable(GL_TEXTURE_2D);
	m_draw(&m, GL_TRIANGLES, 0);
}

/* Denial's liquid surface recipe (plugins/denial_desktop/widgets/liquid):
 * a damped spring for the level and one for the surface, which leans with
 * the level's speed; the surface line is a Gaussian bump at the pour point
 * plus a tilt and a travelling wave. */
static void liquid_spring(float *v, float *x, float target, float k, float z,
			  float dt)
{
	float damp = 2.0f * z * sqrtf(k);
	float h = 1.0f / 480.0f;

	if (dt > 0.2f)
		dt = 0.2f;
	while (dt > 0) {
		float step = dt < h ? dt : h;

		*v += (-k * (*x - target) - damp * (*v)) * step;
		*x += *v * step;
		dt -= step;
	}
}

/* y of the surface at x, for a fill whose level line is [y] across
 * [x0..x1], bulging by [bulge] around [centre] (0..1) at [time] */
static float liquid_y(float y, float x, float x0, float x1, float centre,
		      float bulge, float time)
{
	float w = x1 - x0;
	float t = w > 1 ? (x - x0) / w : 0;
	float spread = fminf(26.0f, fmaxf(5.0f, w * 0.22f));
	float d = (x - (x0 + centre * w)) / spread;
	float tilt = fabsf(bulge) * 0.4f * sinf(time * 22.0f);
	float wave = fabsf(bulge) * 0.3f;

	return y - bulge * expf(-d * d * 0.5f) + tilt * (1.0f - 2.0f * t) +
	       wave * sinf(x / 9.0f - time * 9.0f);
}

/* a rounded rect filled from the bottom up to 'level' (0..1) */
static void liquid_round(float x, float y, float w, float h, float r,
			 float level, float bulge, float time, float centre,
			 float cr, float cg, float cb, float ca)
{
	RP p[128];
	float px[96], py[96];
	Mesh m;
	Mesh *out = batching ? &b_solid : &m;
	int n, i, mrun = 0, start = -1, cnt = 0;
	int idx[128];
	float bottom = y + h, edge, xl, xr, ccx = 0, ccy = 0;
	float calm;

	if (level <= 0.002f || h <= 1.0f)
		return;
	if (level >= 0.998f) {
		solid_round(x, y, w, h, r, cr, cg, cb, ca);
		return;
	}
	calm = fminf(1.0f, fminf(level, 1.0f - level) * 6.0f);
	bulge *= calm * fminf(2.0f, fmaxf(1.0f, w / 76.0f));
	edge = bottom - level * h;
	n = rp_build(x, y, w, h, r, p);

	for (i = 0; i < n; i++) {
		int prev = (i + n - 1) % n;

		if (p[i].y >= edge && p[prev].y < edge) {
			start = i;
			break;
		}
	}
	if (start < 0)
		return;
	for (i = 0; i < n; i++) {
		int j = (start + i) % n;

		if (p[j].y < edge)
			break;
		idx[mrun++] = j;
	}
	if (!mrun)
		return;
	{
		int a = (start + n - 1) % n, b = start;
		float t = (edge - p[a].y) / (p[b].y - p[a].y);

		xl = p[a].x + (p[b].x - p[a].x) * t;
	}
	{
		int a = idx[mrun - 1], b = (a + 1) % n;
		float t = (edge - p[a].y) / (p[b].y - p[a].y);

		xr = p[a].x + (p[b].x - p[a].x) * t;
	}

	px[cnt] = xl; py[cnt] = edge; cnt++;
	for (i = 0; i < mrun; i++) {
		px[cnt] = p[idx[i]].x;
		py[cnt] = p[idx[i]].y;
		cnt++;
	}
	px[cnt] = xr; py[cnt] = edge; cnt++;
	{
		int N = 20;

		for (i = 1; i < N; i++) {
			float xx = xr + (xl - xr) * i / (float)N;

			px[cnt] = xx;
			py[cnt] = liquid_y(edge, xx, xl, xr, centre, bulge,
					   time);
			cnt++;
		}
	}
	for (i = 0; i < cnt; i++) {
		ccx += px[i];
		ccy += py[i];
	}
	ccx /= cnt;
	ccy /= cnt;

	if (!batching)
		m_reset(out);
	for (i = 0; i < cnt; i++) {
		int j = (i + 1) % cnt;

		m_tri(out, ccx, ccy, 0, 0, px[i], py[i], 0, 0,
		      px[j], py[j], 0, 0, cr, cg, cb, ca);
	}
	if (batching)
		return;
	glDisable(GL_TEXTURE_2D);
	m_draw(&m, GL_TRIANGLES, 0);
}

/* one glass panel: refracted wallpaper centre + bevel, then an additive rim */
static void glass_panel(float x, float y, float w, float h, float r,
			float bevel, float strength, float tint_a, float rim_a)
{
	RP p[128];
	float ix[128], iy[128], iu[128], iv[128];
	static Mesh m;
	Mesh *mg = batching ? &b_glass : &m;
	Mesh *mr = batching ? &b_rim : &m;
	int n = rp_build(x, y, w, h, r, p);
	float cx = x + w / 2, cy = y + h / 2;
	float s = glass_bg_tex ? glass_bg_scale : (float)TEX;

	for (int i = 0; i < n; i++) {
		ix[i] = p[i].x - p[i].nx * bevel;
		iy[i] = p[i].y - p[i].ny * bevel;
		iu[i] = (p[i].x - p[i].nx * bevel +
			 p[i].nx * strength * 0.15f) / s;
		iv[i] = (p[i].y - p[i].ny * bevel +
			 p[i].ny * strength * 0.15f) / s;
	}

	if (batching) {
		for (int i = 0; i < n; i++) {
			int j = (i + 1) % n;

			m_tri(mg, cx, cy, cx / s, cy / s,
			      ix[i], iy[i], iu[i], iv[i],
			      ix[j], iy[j], iu[j], iv[j],
			      0.30f, 0.34f, 0.44f, tint_a);
		}
		for (int i = 0; i < n; i++) {
			int j = (i + 1) % n;
			float ou = (p[i].x + p[i].nx * strength) / s;
			float ov = (p[i].y + p[i].ny * strength) / s;
			float ju = (p[j].x + p[j].nx * strength) / s;
			float jv = (p[j].y + p[j].ny * strength) / s;

			m_tri(mg, p[i].x, p[i].y, ou, ov,
			      p[j].x, p[j].y, ju, jv,
			      ix[j], iy[j], iu[j], iv[j],
			      0.55f, 0.65f, 0.85f, tint_a * 0.95f);
			m_tri(mg, p[i].x, p[i].y, ou, ov,
			      ix[j], iy[j], iu[j], iv[j],
			      ix[i], iy[i], iu[i], iv[i],
			      0.55f, 0.65f, 0.85f, tint_a * 0.95f);
		}
		for (int i = 0; i < n; i++) {
			int j = (i + 1) % n;
			float r0x = p[i].x - p[i].nx * 1.0f;
			float r0y = p[i].y - p[i].ny * 1.0f;
			float r1x = p[j].x - p[j].nx * 1.0f;
			float r1y = p[j].y - p[j].ny * 1.0f;

			m_tri(mr, p[i].x, p[i].y, 0, 0,
			      p[j].x, p[j].y, 0, 0,
			      r1x, r1y, 0, 0, 0.85f, 0.92f, 1.0f, rim_a);
			m_tri(mr, p[i].x, p[i].y, 0, 0,
			      r1x, r1y, 0, 0,
			      r0x, r0y, 0, 0, 0.85f, 0.92f, 1.0f, rim_a);
		}
		return;
	}

	glEnable(GL_BLEND);
	glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
	glBindTexture(GL_TEXTURE_2D, glass_bg_tex ? glass_bg_tex :
		       (wallpaper_blur ? wallpaper_blur : wallpaper));
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
	glEnable(GL_TEXTURE_2D);

	/* flat centre */
	m_reset(&m);
	for (int i = 0; i < n; i++) {
		int j = (i + 1) % n;

		m_tri(&m, cx, cy, cx / s, cy / s,
		      ix[i], iy[i], iu[i], iv[i],
		      ix[j], iy[j], iu[j], iv[j],
		      0.30f, 0.34f, 0.44f, tint_a);
	}
	/* bevel: refracted wallpaper, brighter at the rim */
	for (int i = 0; i < n; i++) {
		int j = (i + 1) % n;
		float ou = (p[i].x + p[i].nx * strength) / s;
		float ov = (p[i].y + p[i].ny * strength) / s;
		float ju = (p[j].x + p[j].nx * strength) / s;
		float jv = (p[j].y + p[j].ny * strength) / s;

		m_tri(&m, p[i].x, p[i].y, ou, ov,
		      p[j].x, p[j].y, ju, jv,
		      ix[j], iy[j], iu[j], iv[j],
		      0.55f, 0.65f, 0.85f, tint_a * 0.95f);
		m_tri(&m, p[i].x, p[i].y, ou, ov,
		      ix[j], iy[j], iu[j], iv[j],
		      ix[i], iy[i], iu[i], iv[i],
		      0.55f, 0.65f, 0.85f, tint_a * 0.95f);
	}
	m_draw(&m, GL_TRIANGLES, 1);
	glDisable(GL_TEXTURE_2D);

	/* additive rim */
	m_reset(&m);
	for (int i = 0; i < n; i++) {
		int j = (i + 1) % n;
		float r0x = p[i].x - p[i].nx * 1.0f;
		float r0y = p[i].y - p[i].ny * 1.0f;
		float r1x = p[j].x - p[j].nx * 1.0f;
		float r1y = p[j].y - p[j].ny * 1.0f;

		m_tri(&m, p[i].x, p[i].y, 0, 0, p[j].x, p[j].y, 0, 0,
		      r1x, r1y, 0, 0, 0.85f, 0.92f, 1.0f, rim_a);
		m_tri(&m, p[i].x, p[i].y, 0, 0, r1x, r1y, 0, 0,
		      r0x, r0y, 0, 0, 0.85f, 0.92f, 1.0f, rim_a);
	}
	glBlendFunc(GL_ONE, GL_ONE);
	m_draw(&m, GL_TRIANGLES, 0);
	glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
}

/* ---- icons -------------------------------------------------------------- */

static void circle(float cx, float cy, float r, float cr, float cg, float cb,
		   float ca)
{
	static Mesh m;
	Mesh *out = batching ? &b_solid : &m;

	if (!batching)
		m_reset(out);
	for (int i = 0; i < 16; i++) {
		float a0 = 2 * M_PI * i / 16, a1 = 2 * M_PI * (i + 1) / 16;

		m_tri(out, cx, cy, 0, 0,
		      cx + cosf(a0) * r, cy + sinf(a0) * r, 0, 0,
		      cx + cosf(a1) * r, cy + sinf(a1) * r, 0, 0,
		      cr, cg, cb, ca);
	}
	if (batching)
		return;
	glDisable(GL_TEXTURE_2D);
	m_draw(&m, GL_TRIANGLES, 0);
}

static void thick_line(float x0, float y0, float x1, float y1, float wid,
		       float cr, float cg, float cb, float ca)
{
	float dx = x1 - x0, dy = y1 - y0;
	float l = sqrtf(dx * dx + dy * dy);
	static Mesh m;
	Mesh *out = batching ? &b_solid : &m;

	if (l < 0.001f)
		return;
	float nx = -dy / l * wid / 2, ny = dx / l * wid / 2;
	if (!batching)
		m_reset(out);
	m_tri(out, x0 + nx, y0 + ny, 0, 0, x0 - nx, y0 - ny, 0, 0,
	      x1 - nx, y1 - ny, 0, 0, cr, cg, cb, ca);
	m_tri(out, x0 + nx, y0 + ny, 0, 0, x1 - nx, y1 - ny, 0, 0,
	      x1 + nx, y1 + ny, 0, 0, cr, cg, cb, ca);
	if (batching)
		return;
	glDisable(GL_TEXTURE_2D);
	m_draw(&m, GL_TRIANGLES, 0);
}

static void tri(float x0, float y0, float x1, float y1, float x2, float y2,
		float cr, float cg, float cb, float ca)
{
	static Mesh m;
	glDisable(GL_TEXTURE_2D);

	m_reset(&m);
	m_tri(&m, x0, y0, 0, 0, x1, y1, 0, 0, x2, y2, 0, 0,
	      cr, cg, cb, ca);
	m_draw(&m, GL_TRIANGLES, 0);
}

static void icon_glyph(int kind, float cx, float cy, float s)
{
	switch (kind) {
	case 0: /* Telegram */
		tri(cx - s * 0.30f, cy + s * 0.06f, cx + s * 0.30f, cy - s * 0.26f,
		    cx + s * 0.05f, cy + s * 0.30f, 1, 1, 1, 1);
		tri(cx - s * 0.30f, cy + s * 0.06f, cx + s * 0.05f, cy + s * 0.30f,
		    cx - s * 0.02f, cy + s * 0.02f, 1, 1, 1, 0.85f);
		break;
	case 1: { /* Calls */
		float p[4][2] = {
			{ cx - s * 0.20f, cy + s * 0.22f },
			{ cx - s * 0.08f, cy + s * 0.08f },
			{ cx + s * 0.08f, cy - s * 0.08f },
			{ cx + s * 0.22f, cy - s * 0.22f },
		};

		for (int i = 0; i < 3; i++)
			thick_line(p[i][0], p[i][1], p[i + 1][0], p[i + 1][1],
				   s * 0.12f, 1, 1, 1, 1);
		circle(p[0][0], p[0][1], s * 0.09f, 1, 1, 1, 1);
		circle(p[3][0], p[3][1], s * 0.09f, 1, 1, 1, 1);
		/* earpiece and mouthpiece bars make it read as a handset */
		thick_line(p[0][0] - s * 0.10f, p[0][1] - s * 0.02f,
			   p[0][0] + s * 0.04f, p[0][1] + s * 0.10f,
			   s * 0.08f, 1, 1, 1, 1);
		thick_line(p[3][0] - s * 0.10f, p[3][1] - s * 0.02f,
			   p[3][0] + s * 0.04f, p[3][1] + s * 0.10f,
			   s * 0.08f, 1, 1, 1, 1);
		break;
	}
	case 2: /* Messages */
		solid_round(cx - s * 0.28f, cy - s * 0.22f, s * 0.56f,
			    s * 0.40f, s * 0.10f, 1, 1, 1, 1);
		tri(cx - s * 0.10f, cy + s * 0.16f, cx - s * 0.22f,
		    cy + s * 0.32f, cx + s * 0.02f, cy + s * 0.16f,
		    1, 1, 1, 1);
		break;
	case 3: /* kitty */
		text_draw(&f_mono, 12, cx, cy + 4, ">_", 1, 1, 1, 1, 1, 0);
		break;
	case 4: /* Sensors */
		thick_line(cx - s * 0.30f, cy + s * 0.05f, cx - s * 0.15f,
			   cy - s * 0.15f, 1.8f, 1, 0.85f, 0.2f, 1);
		thick_line(cx - s * 0.15f, cy - s * 0.15f, cx, cy + s * 0.10f,
			   1.8f, 1, 0.85f, 0.2f, 1);
		thick_line(cx, cy + s * 0.10f, cx + s * 0.14f, cy - s * 0.22f,
			   1.8f, 1, 0.85f, 0.2f, 1);
		thick_line(cx + s * 0.14f, cy - s * 0.22f, cx + s * 0.30f,
			   cy + s * 0.04f, 1.8f, 1, 0.85f, 0.2f, 1);
		break;
	case 5: /* Camera */
		circle(cx, cy, s * 0.26f, 0.20f, 0.05f, 0.28f, 1);
		circle(cx, cy, s * 0.13f, 0.45f, 0.25f, 0.65f, 1);
		circle(cx + s * 0.16f, cy - s * 0.20f, s * 0.04f, 0.9f, 0.35f,
		       0.3f, 1);
		break;
	case 6: /* Battery (Denial's low-battery notification icon) */
		thick_line(cx - s * 0.26f, cy - s * 0.12f, cx + s * 0.18f,
			   cy - s * 0.12f, s * 0.07f, 1, 1, 1, 1);
		thick_line(cx - s * 0.26f, cy - s * 0.12f, cx - s * 0.26f,
			   cy + s * 0.12f, s * 0.07f, 1, 1, 1, 1);
		thick_line(cx - s * 0.26f, cy + s * 0.12f, cx + s * 0.18f,
			   cy + s * 0.12f, s * 0.07f, 1, 1, 1, 1);
		thick_line(cx + s * 0.18f, cy - s * 0.12f, cx + s * 0.18f,
			   cy + s * 0.12f, s * 0.07f, 1, 1, 1, 1);
		thick_line(cx + s * 0.22f, cy - s * 0.05f, cx + s * 0.30f,
			   cy - s * 0.05f, s * 0.07f, 1, 1, 1, 1);
		thick_line(cx + s * 0.30f, cy - s * 0.05f, cx + s * 0.30f,
			   cy + s * 0.05f, s * 0.07f, 1, 1, 1, 1);
		break;
	}
}

static void app_tile(float x, float y, float s, int kind, float br,
		     float bg, float bb, const char *label)
{
	glass_panel(x, y, s, s, s * 0.24f, 4, 2.0f, 0.50f, 0.30f);
	solid_round(x + 3, y + 3, s - 6, s - 6, s * 0.20f, br, bg, bb, 0.95f);
	icon_glyph(kind, x + s / 2, y + s / 2, s);
	if (label)
		text_draw(&f_ui, 8, x + s / 2, y + s + 10, label, 1, 1, 1, 0.92f,
			  1, 1);
}

/* ---- system bits -------------------------------------------------------- */

static int battery_level(void)
{
	glob_t g;
	int v = 65;

	if (glob("/sys/class/power_supply/*/capacity", 0, NULL, &g) == 0) {
		FILE *f = fopen(g.gl_pathv[0], "r");

		if (f) {
			if (fscanf(f, "%d", &v) != 1)
				v = 65;
			fclose(f);
		}
		globfree(&g);
	}
	return v;
}

/* BatteryStatus.charging: the Backflip's bq27505 reports Charging / Full /
 * Discharging in the same power_supply directory as capacity. */
static int battery_charging(void)
{
	glob_t g;
	int charging = 0;

	if (glob("/sys/class/power_supply/*/status", 0, NULL, &g) == 0) {
		FILE *f = fopen(g.gl_pathv[0], "r");

		if (f) {
			char status[64] = "";

			if (fgets(status, sizeof(status), f) &&
			    (strcasestr(status, "charging") ||
			     strcasestr(status, "full")))
				charging = 1;
			fclose(f);
		}
		globfree(&g);
	}
	return charging;
}

static void clock_strings(char *hm, size_t hmn, char *date, size_t dn)
{
	time_t t = time(NULL);
	struct tm tm;

	localtime_r(&t, &tm);
	strftime(hm, hmn, "%H:%M", &tm);
	strftime(date, dn, "%A %-d %B", &tm);
}


/* ---- .desktop applications ---------------------------------------------- */
/* Parsing and Exec expansion ported from Denial's
 * packages/denial_flutter_sdk/lib/src/launcher/repositories/
 * desktop_apps_repository.dart and
 * .../launcher/services/desktop_exec_parser.dart. */

typedef struct {
	char id[160];
	char path[512];
	char name[64];
	char generic[64];
	char icon[128];
	char categories[192];
	char exec[256];
	GLuint tex;
	int tw, th;
	int glyph;
	float cr, cg, cb;
} App;

static App apps[DENIAL_MAX_APPS];
static int napps;
static int app_alpha[DENIAL_MAX_APPS];

/* where the six tiles sit on each home page (also the hit boxes for touch) */
static const float tile_pos[6][2] = {
	{ 18, 342 }, { 18, 404 }, { 96, 404 },
	{ 174, 404 }, { 252, 342 }, { 252, 404 },
};
#define APPS_PER_HOME_PAGE 6
static int pressed_app = -1;

static char *trim(char *s)
{
	char *e;

	while (*s && isspace((unsigned char)*s))
		s++;
	e = s + strlen(s);
	while (e > s && isspace((unsigned char)e[-1]))
		*--e = 0;
	return s;
}

static int desktop_bool(const char *value)
{
	char v[16];
	size_t n = 0;

	if (!value)
		return 0;
	while (*value && n + 1 < sizeof(v)) {
		if (!isspace((unsigned char)*value))
			v[n++] = tolower((unsigned char)*value);
		value++;
	}
	v[n] = 0;
	return !strcmp(v, "true") || !strcmp(v, "1");
}

static void desktop_unescape(const char *in, char *out, size_t out_n)
{
	size_t o = 0;

	for (; *in && o + 1 < out_n; in++) {
		char c = *in;

		if (c == '\\' && in[1]) {
			in++;
			c = *in;
			if (c == 's') c = ' ';
			else if (c == 'n') c = '\n';
			else if (c == 't') c = '\t';
			else if (c == 'r') c = '\r';
		}
		out[o++] = c;
	}
	out[o] = 0;
}

static int desktop_list_has(const char *list, const char *needle)
{
	const char *p = list;

	if (!list || !needle || !*needle)
		return 0;
	while (*p) {
		const char *semi = strchr(p, ';');
		size_t len = semi ? (size_t)(semi - p) : strlen(p);

		while (len && isspace((unsigned char)*p)) {
			p++;
			len--;
		}
		while (len && isspace((unsigned char)p[len - 1]))
			len--;
		if (len == strlen(needle) && !strncasecmp(p, needle, len))
			return 1;
		if (!semi)
			break;
		p = semi + 1;
	}
	return 0;
}

/* _matchesCurrentDesktop: Denial is the current desktop when none is set. */
static int desktop_matches_current(const char *only_show_in,
				   const char *not_show_in)
{
	const char *current = getenv("XDG_CURRENT_DESKTOP");
	char copy[128];
	const char *parts[16];
	int nparts = 0;

	if (!current || !*current)
		current = "Denial";
	snprintf(copy, sizeof(copy), "%s", current);
	for (char *p = copy; p && nparts < 16;) {
		char *colon = strchr(p, ':');

		if (colon)
			*colon = 0;
		if (*p)
			parts[nparts++] = p;
		p = colon ? colon + 1 : NULL;
	}
	{
		int matched = 0;

		for (int i = 0; i < nparts; i++) {
			if (desktop_list_has(only_show_in, parts[i])) {
				matched = 1;
				break;
			}
		}
		if (only_show_in && *only_show_in && !matched)
			return 0;
	}
	for (int i = 0; i < nparts; i++)
		if (desktop_list_has(not_show_in, parts[i]))
			return 0;
	return 1;
}

static int desktop_binary_available(const char *command)
{
	char cmd[256];
	const char *path;

	if (!command)
		return 0;
	while (*command && isspace((unsigned char)*command))
		command++;
	snprintf(cmd, sizeof(cmd), "%s", command);
	{
		char *e = cmd + strlen(cmd);

		while (e > cmd && isspace((unsigned char)e[-1]))
			*--e = 0;
	}
	if (!cmd[0])
		return 0;
	if (cmd[0] == '/')
		return access(cmd, X_OK) == 0;
	path = getenv("PATH");
	if (!path || !*path)
		path = "/usr/local/sbin:/usr/local/bin:/usr/bin:/bin";
	for (const char *p = path; p && *p;) {
		const char *colon = strchr(p, ':');
		char dir[256], full[512];
		size_t len = colon ? (size_t)(colon - p) : strlen(p);

		if (len < sizeof(dir)) {
			memcpy(dir, p, len);
			dir[len] = 0;
			if (!dir[0])
				snprintf(dir, sizeof(dir), ".");
			snprintf(full, sizeof(full), "%s/%s", dir, cmd);
			if (access(full, X_OK) == 0)
				return 1;
		}
		p = colon ? colon + 1 : NULL;
	}
	return 0;
}

/* _localizedDesktopValue: Name[locale] / Name[language] / Name. */
static void desktop_locale_keys(char *base, size_t base_n, char *lang,
				size_t lang_n)
{
	const char *locale = getenv("LANG");
	char buf[64];
	char *dot;

	base[0] = lang[0] = 0;
	if (!locale || !*locale)
		return;
	snprintf(buf, sizeof(buf), "%s", locale);
	dot = strchr(buf, '.');
	if (dot)
		*dot = 0;
	snprintf(base, base_n, "%s", buf);
	for (char *p = buf; *p; p++)
		if (*p == '_' || *p == '-') {
			*p = 0;
			break;
		}
	snprintf(lang, lang_n, "%s", buf);
}

static int parse_desktop(const char *path, const char *id, App *a)
{
	FILE *f = fopen(path, "r");
	char line[512];
	char type[32] = "Application";
	char name[64] = "", name_base[64] = "", name_lang[64] = "";
	char generic[64] = "";
	char icon[128] = "", exec[256] = "", categories[192] = "";
	char only[128] = "", not_only[128] = "", try_exec[256] = "";
	char locale_base[32], locale_lang[32];
	char name_key_base[80], name_key_lang[80];
	int sect = 0, hide = 0, terminal = 0;

	if (!f)
		return -1;
	memset(a, 0, sizeof(*a));
	a->glyph = -1;
	a->cr = 0.25f; a->cg = 0.25f; a->cb = 0.35f;
	desktop_locale_keys(locale_base, sizeof(locale_base),
			    locale_lang, sizeof(locale_lang));
	snprintf(name_key_base, sizeof(name_key_base), "Name[%s]", locale_base);
	snprintf(name_key_lang, sizeof(name_key_lang), "Name[%s]", locale_lang);
	while (fgets(line, sizeof(line), f)) {
		char *eq, *k, *v;

		trim(line);
		if (!line[0] || line[0] == '#')
			continue;
		if (line[0] == '[') {
			sect = !strcmp(line, "[Desktop Entry]");
			continue;
		}
		if (!sect)
			continue;
		eq = strchr(line, '=');
		if (!eq)
			continue;
		*eq = 0;
		k = trim(line);
		v = trim(eq + 1);
		if (!strcmp(k, "Type"))
			snprintf(type, sizeof(type), "%s", v);
		else if (!strcmp(k, "Name"))
			snprintf(name, sizeof(name), "%s", v);
		else if (locale_base[0] && !strcmp(k, name_key_base))
			snprintf(name_base, sizeof(name_base), "%s", v);
		else if (locale_lang[0] && !strcmp(k, name_key_lang))
			snprintf(name_lang, sizeof(name_lang), "%s", v);
		else if (!strcmp(k, "GenericName"))
			snprintf(generic, sizeof(generic), "%s", v);
		else if (!strcmp(k, "Icon"))
			snprintf(icon, sizeof(icon), "%s", v);
		else if (!strcmp(k, "Exec"))
			snprintf(exec, sizeof(exec), "%s", v);
		else if (!strcmp(k, "Categories"))
			snprintf(categories, sizeof(categories), "%s", v);
		else if (!strcmp(k, "OnlyShowIn"))
			snprintf(only, sizeof(only), "%s", v);
		else if (!strcmp(k, "NotShowIn"))
			snprintf(not_only, sizeof(not_only), "%s", v);
		else if (!strcmp(k, "TryExec"))
			snprintf(try_exec, sizeof(try_exec), "%s", v);
		else if ((!strcmp(k, "NoDisplay") || !strcmp(k, "Hidden")) &&
			 desktop_bool(v))
			hide = 1;
		else if (!strcmp(k, "Terminal") && desktop_bool(v))
			terminal = 1;
	}
	fclose(f);
	if (strcmp(type, "Application") || hide || terminal)
		return -1;
	if (!desktop_matches_current(only, not_only))
		return -1;
	if (try_exec[0] && !desktop_binary_available(try_exec))
		return -1;
	if (!name[0] || !exec[0])
		return -1;
	{
		const char *chosen = name_base[0] ? name_base :
				     (name_lang[0] ? name_lang : name);
		char unescaped[64];

		desktop_unescape(chosen, unescaped, sizeof(unescaped));
		snprintf(a->name, sizeof(a->name), "%s", unescaped);
	}
	{
		char unescaped[64];

		desktop_unescape(generic, unescaped, sizeof(unescaped));
		snprintf(a->generic, sizeof(a->generic), "%s", unescaped);
	}
	snprintf(a->id, sizeof(a->id), "%s", id ? id : "");
	snprintf(a->path, sizeof(a->path), "%s", path);
	snprintf(a->icon, sizeof(a->icon), "%s", icon);
	snprintf(a->categories, sizeof(a->categories), "%s", categories);
	snprintf(a->exec, sizeof(a->exec), "%s", exec);
	return 0;
}

/* DesktopExecParser: split like the Dart _split, then expand field codes. */
static void desktop_exec_expand(const char *token, const App *a, char *out,
				size_t out_n)
{
	size_t o = 0;
	const char *p = token;

	while (*p && o + 1 < out_n) {
		if (*p == '%' && p[1]) {
			char c = p[1];

			if (c == '%') {
				out[o++] = '%';
				p += 2;
				continue;
			}
			if (c == 'c' || c == 'k') {
				const char *s = c == 'c' ? a->name : a->path;

				while (*s && o + 1 < out_n)
					out[o++] = *s++;
				p += 2;
				continue;
			}
			if (c == 'i' || strchr("fFuUdDnNickvm", c)) {
				p += 2;
				continue;
			}
		}
		out[o++] = *p++;
	}
	out[o] = 0;
	{
		char *s = out, *e;

		while (*s && isspace((unsigned char)*s))
			s++;
		e = s + strlen(s);
		while (e > s && isspace((unsigned char)e[-1]))
			*--e = 0;
		memmove(out, s, (size_t)(e - s) + 1);
	}
}

static int desktop_exec_parse(const char *exec, const App *a,
			      char out[][256], int max)
{
	char tokens[32][256];
	int ntok = 0, nout = 0;
	char buf[256];
	int n = 0, quote = 0, escaped = 0;

	memset(tokens, 0, sizeof(tokens));
	for (const char *p = exec; ; p++) {
		char c = *p;

		if (!c)
			break;
		if (escaped) {
			if (n + 1 < (int)sizeof(buf))
				buf[n++] = c;
			escaped = 0;
			continue;
		}
		if (c == '\\') {
			escaped = 1;
			continue;
		}
		if (quote) {
			if (c == quote)
				quote = 0;
			else if (n + 1 < (int)sizeof(buf))
				buf[n++] = c;
			continue;
		}
		if (c == '"' || c == '\'') {
			quote = c;
			continue;
		}
		if (isspace((unsigned char)c)) {
			if (n > 0 && ntok < 32) {
				buf[n] = 0;
				snprintf(tokens[ntok], sizeof(tokens[ntok]),
					 "%s", buf);
				ntok++;
				n = 0;
			}
			continue;
		}
		if (n + 1 < (int)sizeof(buf))
			buf[n++] = c;
	}
	if (escaped && n + 1 < (int)sizeof(buf))
		buf[n++] = '\\';
	if (n > 0 && ntok < 32) {
		buf[n] = 0;
		snprintf(tokens[ntok], sizeof(tokens[ntok]), "%s", buf);
		ntok++;
	}
	for (int i = 0; i < ntok && nout < max; i++) {
		desktop_exec_expand(tokens[i], a, out[nout], 256);
		if (out[nout][0])
			nout++;
	}
	return nout;
}

static int find_icon(const char *root, const char *icon, char *out, size_t n)
{
	char dir[512];
	const char *home = getenv("HOME");
	const char *dirs[8];
	int nd = 0;

	if (icon[0] == '/') {
		snprintf(out, n, "%s", icon);
		return access(out, R_OK) ? -1 : 0;
	}
	if (root) {
		snprintf(dir, sizeof(dir), "%s/icons", root);
		dirs[nd++] = dir;
	}
	if (home) {
		snprintf(dir, sizeof(dir), "%s/.local/share/icons/hicolor/48x48/apps",
			 home);
		dirs[nd++] = dir;
	}
	dirs[nd++] = "/usr/share/icons/hicolor/48x48/apps";
	dirs[nd++] = "/usr/share/icons/hicolor/64x64/apps";
	dirs[nd++] = "/usr/share/icons/hicolor/128x128/apps";
	dirs[nd++] = "/usr/share/icons/Adwaita/48x48/apps";
	dirs[nd++] = "/usr/share/pixmaps";
	for (int i = 0; i < nd; i++) {
		snprintf(out, n, "%s/%s.png", dirs[i], icon);
		if (!access(out, R_OK))
			return 0;
		snprintf(out, n, "%s/%s.svg", dirs[i], icon);
		if (!access(out, R_OK))
			return 0;
	}
	return -1;
}

static int load_png(const char *path, App *a)
{
	int w, h, ch;
	unsigned char *d = stbi_load(path, &w, &h, &ch, 4);

	if (!d)
		return -1;
	glGenTextures(1, &a->tex);
	glBindTexture(GL_TEXTURE_2D, a->tex);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA,
		     GL_UNSIGNED_BYTE, d);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	stbi_image_free(d);
	a->tw = w;
	a->th = h;
	return 0;
}

static void app_style(App *a)
{
	static const struct {
		const char *key;
		int glyph;
		float r, g, b;
	} st[] = {
		{ "telegram", 0, 0.18f, 0.55f, 0.95f },
		{ "call", 1, 0.15f, 0.45f, 0.85f },
		{ "phone", 1, 0.15f, 0.45f, 0.85f },
		{ "message", 2, 0.15f, 0.75f, 0.30f },
		{ "chat", 2, 0.15f, 0.75f, 0.30f },
		{ "sms", 2, 0.15f, 0.75f, 0.30f },
		{ "kitty", 3, 0.05f, 0.05f, 0.07f },
		{ "terminal", 3, 0.05f, 0.05f, 0.07f },
		{ "console", 3, 0.05f, 0.05f, 0.07f },
		{ "sensor", 4, 0.05f, 0.05f, 0.07f },
		{ "camera", 5, 0.90f, 0.90f, 0.94f },
	};
	char key[256];

	snprintf(key, sizeof(key), "%s %s", a->icon, a->name);
	for (char *p = key; *p; p++)
		*p = tolower((unsigned char)*p);
	for (size_t i = 0; i < sizeof(st) / sizeof(st[0]); i++) {
		if (strstr(key, st[i].key)) {
			a->glyph = st[i].glyph;
			a->cr = st[i].r;
			a->cg = st[i].g;
			a->cb = st[i].b;
			return;
		}
	}
}

static int scan_dir(const char *dir, App *out, int n, int max)
{
	char pat[512], id[160];
	glob_t g;

	snprintf(pat, sizeof(pat), "%s/*.desktop", dir);
	if (glob(pat, 0, NULL, &g))
		return n;
	for (size_t i = 0; i < g.gl_pathc && n < max; i++) {
		App a;
		int dup = 0;
		const char *base = strrchr(g.gl_pathv[i], '/');

		base = base ? base + 1 : g.gl_pathv[i];
		snprintf(id, sizeof(id), "%s", base);
		if (parse_desktop(g.gl_pathv[i], id, &a))
			continue;
		for (int j = 0; j < n; j++)
			if (!strcmp(out[j].id, a.id) ||
			    !strcasecmp(out[j].name, a.name))
				dup = 1;
		if (!dup)
			out[n++] = a;
	}
	globfree(&g);
	return n;
}

static int app_alpha_cmp(const void *pa, const void *pb)
{
	int a = *(const int *)pa, b = *(const int *)pb;
	int c = strcasecmp(apps[a].name, apps[b].name);

	if (c)
		return c;
	return strcmp(apps[a].id, apps[b].id);
}

static int scan_apps(const char *root, App *out, int max)
{
	char dir[512];
	const char *home = getenv("HOME");
	int n = 0;

	if (root) {
		snprintf(dir, sizeof(dir), "%s/applications", root);
		n = scan_dir(dir, out, n, max);
	}
	n = scan_dir("/usr/share/applications", out, n, max);
	n = scan_dir("/usr/local/share/applications", out, n, max);
	if (home) {
		snprintf(dir, sizeof(dir), "%s/.local/share/applications", home);
		n = scan_dir(dir, out, n, max);
	}
	for (int i = 0; i < n; i++) {
		char path[512];

		app_style(&out[i]);
		if (out[i].icon[0] &&
		    !find_icon(root, out[i].icon, path, sizeof(path)) &&
		    strstr(path, ".png"))
			load_png(path, &out[i]);
		app_alpha[i] = i;
	}
	qsort(app_alpha, (size_t)n, sizeof(app_alpha[0]), app_alpha_cmp);
	return n;
}

static void texture_quad(GLuint tex, float x, float y, float w, float h)
{
	static Mesh m;

	m_reset(&m);
	m_tri(&m, x, y, 0, 0, x + w, y, 1, 0, x + w, y + h, 1, 1,
	      1, 1, 1, 1);
	m_tri(&m, x, y, 0, 0, x + w, y + h, 1, 1, x, y + h, 0, 1,
	      1, 1, 1, 1);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
	glEnable(GL_TEXTURE_2D);
	m_draw(&m, GL_TRIANGLES, 1);
	glDisable(GL_TEXTURE_2D);
}

static void texture_quad_s(GLuint tex, float x, float y, float w, float h,
			   float a, float s)
{
	static Mesh m;

	m_reset(&m);
	m_tri(&m, x, y, x / s, y / s,
	      x + w, y, (x + w) / s, y / s,
	      x + w, y + h, (x + w) / s, (y + h) / s,
	      1, 1, 1, a);
	m_tri(&m, x, y, x / s, y / s,
	      x + w, y + h, (x + w) / s, (y + h) / s,
	      x, y + h, x / s, (y + h) / s,
	      1, 1, 1, a);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
	glEnable(GL_TEXTURE_2D);
	m_draw(&m, GL_TRIANGLES, 1);
	glDisable(GL_TEXTURE_2D);
}

static void texture_quad_a(GLuint tex, float x, float y, float w, float h,
			   float a)
{
	texture_quad_s(tex, x, y, w, h, a, TEX);
}

static void app_tile_dyn(float x, float y, float sz, App *a)
{
	glass_panel(x, y, sz, sz, sz * 0.24f, 4, 2.0f, 0.50f, 0.14f);
	if (a->tex) {
		float sc = fminf((sz - 10) / a->tw, (sz - 10) / a->th);
		float dw = a->tw * sc, dh = a->th * sc;

		solid_round(x + 3, y + 3, sz - 6, sz - 6, sz * 0.20f,
			    0.10f, 0.10f, 0.14f, 0.65f);
		texture_quad(a->tex, x + (sz - dw) / 2, y + (sz - dh) / 2,
			     dw, dh);
	} else {
		solid_round(x + 3, y + 3, sz - 6, sz - 6, sz * 0.20f,
			    a->cr, a->cg, a->cb, 0.95f);
		if (a->glyph >= 0) {
			icon_glyph(a->glyph, x + sz / 2, y + sz / 2, sz);
		} else {
			char c[2] = { a->name[0], 0 };

			text_draw(&f_ui, 16, x + sz / 2, y + sz / 2 + 6, c,
				  1, 1, 1, 1, 1, 1);
		}
	}
	if (pressed_app >= 0 && pressed_app < napps &&
	    &apps[pressed_app] == a)
		solid_round(x + 2, y + 2, sz - 4, sz - 4, sz * 0.21f,
			    1, 1, 1, 0.20f);
	text_draw(&f_ui, 9, x + sz / 2, y + sz + 10, a->name,
		  1, 1, 1, 0.92f, 1, 1);
}


/* ---- volume, input, ALSA, slider ---------------------------------------- */

static float vol = 48, vol_target = 48, vol_vel;
static float wave_amp, wave_phase, slider_def, wave_dir;
static float bright_amp, bright_dir, bright_vel, bright_prev;
static float tile_phase;        /* toggle fills ripple on their own phase */
static float liquid_clock;
static int qc_anim;
static int alsa_fd = -1, last_alsa = -1;
static int evfds[4], nev;
static int abs_minx, abs_maxx = 319, abs_miny, abs_maxy = 479;
static int touch_x, touch_y, touch_down;
static int bat_cache = 65;
static int bat_charging;

/* a liquid surface follows the speed of its level and rings down after */
static void liquid_anim(float *amp, float *dir, float vel, float dt)
{
	float speed = fabsf(vel);
	float want_amp = speed * 0.55f;
	float want_dir = vel * 0.06f;

	if (want_amp > 9.0f)
		want_amp = 9.0f;
	if (want_amp >= *amp)
		*amp += (want_amp - *amp) * fminf(1.0f, dt * 22.0f);
	else
		*amp *= expf(-dt * 1.9f);
	if (*amp < 0.35f)
		*amp = 0;
	if (want_dir > 1.0f)
		want_dir = 1.0f;
	if (want_dir < -1.0f)
		want_dir = -1.0f;
	*dir += (want_dir - *dir) * fminf(1.0f, dt * 14.0f);
	if (fabsf(*dir) < 0.02f)
		*dir = 0;
}

static double now_s(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec * 1e-9;
}

static void alsa_init(void)
{
	alsa_fd = open("/dev/snd/controlC0", O_RDWR | O_NONBLOCK);
}

static void alsa_set(int pct)
{
	struct snd_ctl_elem_value v;

	if (alsa_fd < 0)
		return;
	memset(&v, 0, sizeof(v));
	v.id.iface = SNDRV_CTL_ELEM_IFACE_MIXER;
	strncpy((char *)v.id.name, "Master Playback Volume",
		sizeof(v.id.name) - 1);
	v.value.integer.value[0] = pct;
	ioctl(alsa_fd, SNDRV_CTL_IOCTL_ELEM_WRITE, &v);
}

static void vol_target_set(float v)
{
	if (v < 0)
		v = 0;
	if (v > 100)
		v = 100;
	if (fabsf(v - vol_target) > 0.5f) {
		wave_amp = fmaxf(wave_amp, 9.0f);
		wave_phase = 0;
		vol_hud_until = now_s() + 2.5;
		panel_blur_dirty = 1;
	}
	vol_target = v;
}

static void vol_update(float dt)
{
	float prev = vol;
	float diff = vol_target - vol;
	int iv;

	if (dt < 0.001f)
		dt = 0.001f;
	vol += diff * fminf(1.0f, dt * 9.0f);
	if (fabsf(vol_target - vol) < 0.05f)
		vol = vol_target;
	if (vol < 0)
		vol = 0;
	if (vol > 100)
		vol = 100;
	vol_vel = (vol - prev) / dt;

	/* the wave rides the bar's speed, then rings down with a few
	 * oscillations instead of stopping dead */
	liquid_anim(&wave_amp, &wave_dir, vol_vel, dt);
	if (wave_amp > 0)
		wave_phase += dt * 11.0f;
	{
		float want = vol_vel * 0.08f;

		if (want > 5.0f) want = 5.0f;
		if (want < -5.0f) want = -5.0f;
		slider_def += (want - slider_def) * fminf(1.0f, dt * 14.0f);
	}
	iv = (int)(vol + 0.5f);
	if (iv != last_alsa) {
		alsa_set(iv);
		last_alsa = iv;
	}
}


/* ---- pull-down panels: state, brightness, gestures --------------------- */

enum {
	QV_NONE, QV_BRIGHT, QV_VOL, QV_BAT
};
enum {
	QI_WIFI, QI_BT, QI_SIG, QI_SILENT, QI_ROT, QI_REC,
	QI_DESK, QI_SUN, QI_SPK, QI_GEAR, QI_POWER, QI_FLASH, QI_BATT
};
enum {
	QT_WIDE, QT_SQUARE, QT_SLIDER, QT_BAR
};

typedef struct {
	const char *label;
	const char *sub;
	float x, y, w, h;
	int kind;
	int icon;
	int on;
	int value;
	float fill;     /* toggle fill, 0 off .. 1 on */
	float fill_v;   /* its spring velocity */
	float surf;     /* surface bulge spring */
	float surf_v;
	float ptime;    /* pour clock */
	float centre;   /* where the finger landed, 0..1 across the tile */
} QcTile;

/* Modular control-centre layout: add a row here and it is drawn and hit
 * tested.  Coordinates are 320x480. */
static QcTile qc[] = {
	{ "Wi-Fi", "Off", 18, 92, 138, 42, QT_WIDE, QI_WIFI, 0, QV_NONE },
	{ "Bluetooth", "Off", 164, 92, 138, 42, QT_WIDE, QI_BT, 0, QV_NONE },
	{ NULL, NULL, 18, 140, 62, 104, QT_SLIDER, QI_SUN, 0, QV_BRIGHT },
	{ NULL, NULL, 88, 140, 62, 104, QT_SLIDER, QI_SPK, 0, QV_VOL },
	{ "Mobile data", "Not connected", 164, 140, 138, 44, QT_WIDE, QI_SIG, 0, QV_NONE },
	{ "Silent", NULL, 164, 190, 64, 54, QT_SQUARE, QI_SILENT, 0, QV_NONE },
	{ "Auto-rotate", NULL, 18, 250, 62, 58, QT_SQUARE, QI_ROT, 1, QV_NONE },
	{ "Screen recording", NULL, 88, 250, 62, 58, QT_SQUARE, QI_REC, 0, QV_NONE },
	{ "Desktop view", "Off", 164, 250, 138, 58, QT_WIDE, QI_DESK, 0, QV_NONE },
	{ "Flashlight", "Off", 238, 190, 64, 54, QT_SQUARE, QI_FLASH, 0, QV_NONE },
	{ "Battery", NULL, 18, 314, 284, 32, QT_BAR, QI_BATT, 0, QV_BAT },
};
#define NQC ((int)(sizeof(qc) / sizeof(qc[0])))

static int panel_mode;          /* 0 closed, 1 notifications, 2 control centre */
static int panel_open;          /* target */
static int panel_pending;       /* finger down in the top strip */
static int panel_drag;          /* the top strip drag is active */
static int console_fd = -1;
static int blank_fd = -1;
static int force_full;
static int fps_shown = -1;      /* on-screen counter (A130_FPS) */
static int fps_dirty;
static GLuint ftex;
#define FTW 64
#define FTH 18
static unsigned char fbuf[FTW * FTH * 4];
static int panel_was_drawn;
static int swing_frame;

/* run a .desktop app; the console goes back to graphics mode and the
 * home is redrawn in full once it exits. Exec is parsed with Denial's
 * DesktopExecParser rules (quotes, escapes and %field codes). */
static void launch_app(App *a)
{
	char parsed[32][256];
	char *argv[33];
	int argc;
	pid_t pid;

	if (!a || !a->exec[0])
		return;
	argc = desktop_exec_parse(a->exec, a, parsed, 32);
	if (argc <= 0)
		return;
	for (int i = 0; i < argc; i++)
		argv[i] = parsed[i];
	argv[argc] = NULL;
	if (console_fd >= 0)
		ioctl(console_fd, KDSETMODE, KD_TEXT);
	pid = fork();
	if (pid == 0) {
		int fd;

		setsid();
		/* a terminal app takes over the phone's console */
		fd = open("/dev/tty0", O_RDWR);
		if (fd >= 0) {
			ioctl(fd, TIOCSCTTY, 0);
			dup2(fd, 0);
			dup2(fd, 1);
			dup2(fd, 2);
			if (fd > 2)
				close(fd);
		}
		execvp(argv[0], argv);
		if (a->exec[0])
			execl("/bin/sh", "sh", "-c", a->exec, (char *)NULL);
		_exit(127);
	}
	if (pid > 0) {
		int st;

		while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
			;
	}
	if (console_fd >= 0)
		ioctl(console_fd, KDSETMODE, KD_GRAPHICS);
	force_full = 1;
	panel_blur_ready = 0;
}

static int panel_slider = -1;   /* control-centre slider being dragged */
static int panel_dirty_tile = -1;   /* one tile needs a repaint */
static float panel_p;           /* 0 closed .. 1 open */
static int panel_down_x, panel_down_y;
static int panel_drag_y0;       /* y where the current drag started */
static float panel_drag_p0;     /* panel_p at that moment */
static int ui_dirty;

/* Ported Denial mobile navigation state: paged home, app drawer, lock
 * screen, power menu and the shade's card gestures. */
static char self_dir_path[512] = ".";
static int locked;
static int power_menu_open;
static int power_armed = -1;
static int info_open;
static int drawer_open;
static int drawer_drag;         /* dragging the open drawer */
static int drawer_drag_y0;
static float drawer_p;          /* 0 closed .. 1 open */
static float drawer_drag_p0;
static float drawer_scroll;
static float drawer_scroll_start;
static int drawer_scroll_drag;
static int drawer_down_y;
static int drawer_pressed = -1;
static int drawer_press_moved;
static int home_gesture_pending;
static int home_swipe;
static int home_down_x, home_down_y;
static float home_page_p;
static int home_page_target;
static float home_drag_p0;
static int locked_touch_down;
static int locked_y0;

/* Notification card drag/tap state, filled from notif_layout. */
static struct NotifLayout notif_layout[MAX_NOTIF_LAYOUT];
static int notif_layout_n;
static int notif_drag_index = -1;
static float notif_drag_dx;
static int notif_press_x;
static int notif_press_moved;
static char notif_press_key[64];
static int notif_press_hit = -1;

static int notif_count(void);
static void notif_clear_all(void);
static int notif_remove_id(int id);
static void notif_remove_key(const char *key);
static void notif_expanded_toggle(const char *key);

#define DRAWER_COLS 4
#define DRAWER_CELL_W 76.0f
#define DRAWER_CELL_H 78.0f
#define DRAWER_X 8.0f
#define DRAWER_Y 68.0f

static int home_page_count(void)
{
	int n = (napps + APPS_PER_HOME_PAGE - 1) / APPS_PER_HOME_PAGE;

	return n < 1 ? 1 : n;
}

static int home_tile_hit(int tx, int ty)
{
	int page = (int)(home_page_p + 0.5f);
	int slots = napps - page * APPS_PER_HOME_PAGE;

	if (slots > APPS_PER_HOME_PAGE)
		slots = APPS_PER_HOME_PAGE;
	for (int i = 0; i < slots; i++) {
		if (tx >= tile_pos[i][0] - 2 &&
		    tx <= tile_pos[i][0] + 42 &&
		    ty >= tile_pos[i][1] - 2 &&
		    ty <= tile_pos[i][1] + 42)
			return page * APPS_PER_HOME_PAGE + i;
	}
	return -1;
}

static float drawer_max_scroll(void)
{
	int rows = (napps + DRAWER_COLS - 1) / DRAWER_COLS;
	float content = rows * DRAWER_CELL_H;
	float visible = H - DRAWER_Y - 10.0f;

	return content > visible ? content - visible : 0;
}

static int drawer_hit(int tx, int ty)
{
	int rows, col, row, idx;

	if (drawer_p < 0.99f || ty < DRAWER_Y - 4)
		return -1;
	if (tx < DRAWER_X || tx >= DRAWER_X + DRAWER_COLS * DRAWER_CELL_W)
		return -1;
	col = (int)((tx - DRAWER_X) / DRAWER_CELL_W);
	row = (int)((ty - DRAWER_Y + drawer_scroll) / DRAWER_CELL_H);
	rows = (napps + DRAWER_COLS - 1) / DRAWER_COLS;
	if (col < 0 || col >= DRAWER_COLS || row < 0 || row >= rows)
		return -1;
	idx = row * DRAWER_COLS + col;
	if (idx >= napps)
		return -1;
	return app_alpha[idx];
}

static int read_sys_int(const char *path);

static void sysfs_write(const char *path, const char *value)
{
	FILE *f = fopen(path, "w");

	if (f) {
		fputs(value, f);
		fclose(f);
	}
}

static int rfkill_state(const char *type)
{
	glob_t g;
	int state = -1;

	if (glob("/sys/class/rfkill/rfkill*", 0, NULL, &g))
		return -1;
	for (size_t i = 0; i < g.gl_pathc; i++) {
		char path[512], kind[64] = "";
		FILE *f;

		snprintf(path, sizeof(path), "%s/type", g.gl_pathv[i]);
		f = fopen(path, "r");
		if (!f)
			continue;
		if (fgets(kind, sizeof(kind), f)) {
			char *e = kind + strlen(kind);

			while (e > kind && isspace((unsigned char)e[-1]))
				*--e = 0;
		}
		fclose(f);
		if (strcmp(kind, type))
			continue;
		snprintf(path, sizeof(path), "%s/state", g.gl_pathv[i]);
		{
			int v = read_sys_int(path);

			state = v < 0 ? -1 : (v > 0);
		}
		break;
	}
	globfree(&g);
	return state;
}

static int rfkill_toggle(const char *type)
{
	glob_t g;
	int result = -1;

	if (glob("/sys/class/rfkill/rfkill*", 0, NULL, &g))
		return -1;
	for (size_t i = 0; i < g.gl_pathc; i++) {
		char path[512], kind[64] = "";
		FILE *f;

		snprintf(path, sizeof(path), "%s/type", g.gl_pathv[i]);
		f = fopen(path, "r");
		if (!f)
			continue;
		if (fgets(kind, sizeof(kind), f)) {
			char *e = kind + strlen(kind);

			while (e > kind && isspace((unsigned char)e[-1]))
				*--e = 0;
		}
		fclose(f);
		if (strcmp(kind, type))
			continue;
		snprintf(path, sizeof(path), "%s/state", g.gl_pathv[i]);
		{
			int v = read_sys_int(path);

			if (v >= 0) {
				sysfs_write(path, v > 0 ? "0\n" : "1\n");
				result = v > 0 ? 0 : 1;
			}
		}
		break;
	}
	globfree(&g);
	return result;
}

static int flashlight_state(void)
{
	glob_t g;
	int on = 0;

	if (glob("/sys/class/leds/*flashlight*/brightness", 0, NULL, &g) == 0) {
		on = read_sys_int(g.gl_pathv[0]) > 0;
		globfree(&g);
	}
	return on;
}

static int flashlight_toggle(void)
{
	glob_t gb, gm;
	int on = 0;

	if (glob("/sys/class/leds/*flashlight*/brightness", 0, NULL, &gb))
		return 0;
	on = read_sys_int(gb.gl_pathv[0]) > 0;
	if (glob("/sys/class/leds/*flashlight*/max_brightness", 0, NULL, &gm)
	    == 0) {
		int max = read_sys_int(gm.gl_pathv[0]);

		if (max <= 0)
			max = 1;
		if (on) {
			sysfs_write(gb.gl_pathv[0], "0\n");
			on = 0;
		} else {
			char b[32];

			snprintf(b, sizeof(b), "%d\n", max);
			sysfs_write(gb.gl_pathv[0], b);
			on = 1;
		}
		globfree(&gm);
	}
	globfree(&gb);
	return on;
}

static const char *wifi_label(void)
{
	int s = rfkill_state("wlan");

	if (s >= 0)
		return s ? "On" : "Off";
	if (!access("/sys/class/net/wlan0", F_OK))
		return "Connected";
	return "Off";
}

static const char *bt_label(void)
{
	int s = rfkill_state("bluetooth");

	if (s >= 0)
		return s ? "On" : "Off";
	return !access("/sys/class/bluetooth/hci0", F_OK) ? "On" : "Off";
}

static float bright_pct = 75.0f;
static int bright_max = 32, bright_last = -1;
static const char *bright_path;

static int read_sys_int(const char *path)
{
	FILE *f = fopen(path, "r");
	int v = -1;

	if (f) {
		if (fscanf(f, "%d", &v) != 1)
			v = -1;
		fclose(f);
	}
	return v;
}

static void bright_init(void)
{
	static const char *paths[] = {
		"/sys/class/backlight/backlight/brightness",
		"/sys/class/leds/lcd-backlight/brightness",
		NULL,
	};

	for (int i = 0; paths[i]; i++) {
		if (!access(paths[i], R_OK | W_OK)) {
			bright_path = paths[i];
			break;
		}
	}
	if (!bright_path)
		return;
	if (strstr(bright_path, "/backlight/")) {
		int m = read_sys_int("/sys/class/backlight/backlight/max_brightness");

		if (m > 0)
			bright_max = m;
	} else {
		bright_max = 255;
	}
	{
		int v = read_sys_int(bright_path);

		if (v >= 0)
			bright_pct = v * 100.0f / bright_max;
	}
}

static void bright_set(int pct)
{
	int v;
	FILE *f;

	if (!bright_path)
		return;
	if (pct < 0)
		pct = 0;
	if (pct > 100)
		pct = 100;
	v = (int)(pct * bright_max / 100.0f + 0.5f);
	if (v == bright_last)
		return;
	bright_last = v;
	f = fopen(bright_path, "w");
	if (f) {
		fprintf(f, "%d\n", v);
		fclose(f);
	}
}

static int qc_hit(int tx, int ty)
{
	for (int i = 0; i < NQC; i++) {
		QcTile *t = &qc[i];

		if (tx >= t->x && tx <= t->x + t->w &&
		    ty >= t->y && ty <= t->y + t->h)
			return i;
	}
	return -1;
}

static int qc_index(int icon)
{
	for (int i = 0; i < NQC; i++)
		if (qc[i].icon == icon)
			return i;
	return -1;
}

static void qc_init_states(void)
{
	int i, s;

	i = qc_index(QI_WIFI);
	if (i >= 0) {
		s = rfkill_state("wlan");
		if (s < 0)
			s = access("/sys/class/net/wlan0", F_OK) == 0;
		qc[i].on = s > 0;
	}
	i = qc_index(QI_BT);
	if (i >= 0) {
		s = rfkill_state("bluetooth");
		if (s < 0)
			s = access("/sys/class/bluetooth/hci0", F_OK) == 0;
		qc[i].on = s > 0;
	}
	i = qc_index(QI_FLASH);
	if (i >= 0)
		qc[i].on = flashlight_state();
}

static void qc_toggle(int i)
{
	QcTile *t = &qc[i];

	if (i < 0 || i >= NQC)
		return;
	switch (t->icon) {
	case QI_WIFI: {
		int s = rfkill_toggle("wlan");

		t->on = s >= 0 ? s : !t->on;
		break;
	}
	case QI_BT: {
		int s = rfkill_toggle("bluetooth");

		t->on = s >= 0 ? s : !t->on;
		break;
	}
	case QI_FLASH:
		t->on = flashlight_toggle();
		break;
	default:
		t->on = !t->on;
		break;
	}
	ui_dirty = 1;
}

enum {
	PA_LOCK, PA_RESTART_DENIAL, PA_REBOOT, PA_POWEROFF
};

static void power_btn_pos(int i, float *cx, float *cy)
{
	*cx = 67.0f + 62.0f * i;
	*cy = 214.0f;
}

static int power_hit(int tx, int ty)
{
	for (int i = 0; i < 4; i++) {
		float cx, cy, dx, dy;

		power_btn_pos(i, &cx, &cy);
		dx = tx - cx;
		dy = ty - cy;
		if (dx * dx + dy * dy <= 27.0f * 27.0f)
			return i;
	}
	return -1;
}

static void enter_lock_screen(void)
{
	locked = 1;
	power_menu_open = 0;
	power_armed = -1;
	info_open = 0;
	drawer_open = 0;
	drawer_p = 0;
	drawer_drag = 0;
	panel_open = 0;
	panel_mode = 0;
	panel_p = 0;
	panel_drag = 0;
	panel_pending = 0;
	locked_touch_down = 0;
	force_full = 1;
}

static void power_action(int action)
{
	if (action == PA_LOCK) {
		enter_lock_screen();
		return;
	}
	if (action == PA_RESTART_DENIAL) {
		if (console_fd >= 0)
			ioctl(console_fd, KDSETMODE, KD_TEXT);
		execl("/proc/self/exe", "glasshome", self_dir_path, (char *)NULL);
		if (console_fd >= 0)
			ioctl(console_fd, KDSETMODE, KD_GRAPHICS);
		return;
	}
	sync();
	if (action == PA_REBOOT) {
		reboot(RB_AUTOBOOT);
		execlp("reboot", "reboot", (char *)NULL);
	} else if (action == PA_POWEROFF) {
		reboot(RB_POWER_OFF);
		execlp("poweroff", "poweroff", (char *)NULL);
	}
}

static void panel_slider_set(int i, int ty)
{
	QcTile *t = &qc[i];
	float v = (t->y + t->h - 6 - ty) * 100.0f / (t->h - 12);

	if (v < 0)
		v = 0;
	if (v > 100)
		v = 100;
	if (t->value == QV_BRIGHT) {
		bright_pct = v;
		bright_set((int)(v + 0.5f));
	} else if (t->value == QV_VOL) {
		vol_target_set(v);
	}
	ui_dirty = 1;
}

static void panel_touch_down(int tx, int ty)
{
	panel_down_x = tx;
	panel_down_y = ty;
	panel_slider = -1;

	if (power_menu_open) {
		int hit = power_hit(tx, ty);

		if (hit < 0) {
			power_menu_open = 0;
			power_armed = -1;
			force_full = 1;
			return;
		}
		if (hit == PA_LOCK) {
			power_action(PA_LOCK);
			return;
		}
		if (power_armed == hit) {
			power_action(hit);
			return;
		}
		power_armed = hit;
		force_full = 1;
		return;
	}
	if (info_open) {
		info_open = 0;
		force_full = 1;
		return;
	}
	if (locked) {
		locked_touch_down = 1;
		locked_y0 = ty;
		panel_down_y = ty;
		force_full = 1;
		return;
	}
	if (drawer_p > 0.5f) {
		int hit = drawer_hit(tx, ty);

		if (hit >= 0) {
			drawer_pressed = hit;
			drawer_press_moved = 0;
			drawer_down_y = ty;
			return;
		}
		drawer_scroll_drag = 1;
		drawer_scroll_start = drawer_scroll;
		drawer_drag_y0 = ty;
		drawer_drag_p0 = drawer_p;
		drawer_pressed = -1;
		return;
	}
	if (panel_p > 0.01f) {
		if (panel_mode == 2 && panel_p > 0.5f) {
			if (ty >= 27 && ty <= 57) {
				if (tx >= 222 && tx <= 258) {
					info_open = 1;
					panel_open = 0;
					force_full = 1;
					return;
				}
				if (tx >= 262 && tx <= 298) {
					power_menu_open = 1;
					power_armed = -1;
					panel_open = 0;
					force_full = 1;
					return;
				}
			}
			int i = qc_hit(tx, ty);

			if (i >= 0) {
				if (qc[i].kind == QT_SLIDER) {
					panel_slider = i;
					panel_slider_set(i, ty);
					panel_dirty_tile = i;
				} else if (qc[i].kind != QT_BAR) {
					float cx = (tx - qc[i].x) / qc[i].w;

					if (cx < 0.05f) cx = 0.05f;
					if (cx > 0.95f) cx = 0.95f;
					qc[i].centre = cx;
					qc_toggle(i);
					panel_dirty_tile = i;
				}
				return;
			}
		}
		if (ty > 460) {
			panel_open = 0;
			return;
		}
		if (panel_mode == 1 && panel_p > 0.5f) {
			if (notif_count() > 0 && ty >= 428 && ty <= 456 &&
			    tx >= W / 2 - 46 && tx <= W / 2 + 46) {
				notif_clear_all();
				force_full = 1;
				return;
			}
			if (ty >= 142 && ty <= 402) {
				int hit = -1;

				for (int k = 0; k < notif_layout_n; k++) {
					struct NotifLayout *l = &notif_layout[k];

					if (tx >= l->x && tx <= l->x + l->w &&
					    ty >= l->y && ty <= l->y + l->h) {
						hit = k;
						break;
					}
				}
				if (hit >= 0) {
					notif_drag_index = hit;
					notif_drag_dx = 0;
					notif_press_x = tx;
					notif_press_moved = 0;
					notif_press_hit = hit;
					snprintf(notif_press_key,
						 sizeof(notif_press_key), "%s",
						 notif_layout[hit].group);
					return;
				}
			}
		}
		/* an upward drag follows the finger and closes it */
		panel_drag_p0 = panel_p;
		panel_drag_y0 = ty;
		panel_drag = 1;
		return;
	}
	if (ty < 90) {
		/* only a drag opens a panel; a tap on the strip does nothing */
		panel_pending = 1;
		panel_drag_p0 = 0;
		panel_drag_y0 = ty;
		panel_mode = tx < W / 2 ? 1 : 2;
		return;
	}
	if (vol_hud_a > 0.01f && tx >= 288 && tx <= 316 &&
	    ty >= 148 && ty <= 344) {
		/* the home volume pill follows the finger from the touch */
		vol_target_set((344 - ty) * 100.0f / 196.0f);
		return;
	}
	/* Denial home surface: a drag chooses shade (down), app drawer (up)
	 * or a page turn (horizontal) after the release; a tap launches. */
	pressed_app = home_tile_hit(tx, ty);
	home_gesture_pending = 1;
	home_swipe = 0;
	home_down_x = tx;
	home_down_y = ty;
	home_drag_p0 = home_page_p;
	drawer_drag = 0;
	drawer_pressed = -1;
	drawer_press_moved = 0;
	notif_drag_index = -1;
}

static void panel_touch_move(int tx, int ty)
{
	if (power_menu_open || info_open)
		return;
	if (locked) {
		if (locked_touch_down)
			panel_down_y = ty;
		return;
	}
	if (drawer_drag) {
		float p = drawer_drag_p0 +
			  (drawer_drag_y0 - ty) / (float)(H * 0.55f);

		if (p < 0)
			p = 0;
		if (p > 1)
			p = 1;
		drawer_p = p;
		force_full = 1;
		return;
	}
	if (drawer_p > 0.5f) {
		if (drawer_pressed >= 0) {
			if (abs(ty - drawer_down_y) > 8 ||
			    abs(tx - panel_down_x) > 8) {
				drawer_pressed = -1;
				drawer_press_moved = 1;
				drawer_scroll_drag = 1;
				drawer_scroll_start = drawer_scroll;
				drawer_drag_y0 = ty;
				drawer_drag_p0 = drawer_p;
			} else {
				return;
			}
		}
		if (drawer_scroll_drag) {
			int dy = ty - drawer_drag_y0;

			if (drawer_scroll <= 0.01f && dy > 8) {
				drawer_scroll_drag = 0;
				drawer_drag = 1;
				drawer_drag_p0 = drawer_p;
				drawer_drag_y0 = ty;
				return;
			}
			drawer_scroll = drawer_scroll_start - dy;
			{
				float max = drawer_max_scroll();

				if (drawer_scroll < 0)
					drawer_scroll = 0;
				if (drawer_scroll > max)
					drawer_scroll = max;
			}
			force_full = 1;
			return;
		}
		return;
	}
	if (panel_p > 0.01f) {
		if (panel_mode == 1 && notif_drag_index >= 0) {
			notif_drag_dx = tx - notif_press_x;
			if (fabsf(notif_drag_dx) > 4.0f)
				notif_press_moved = 1;
			force_full = 1;
			return;
		}
		if (panel_pending && !panel_drag) {
			if (ty - panel_down_y > 8) {
				panel_drag = 1;
				panel_pending = 0;
				panel_drag_y0 = panel_down_y;
				panel_drag_p0 = 0;
				panel_mode = panel_down_x < W / 2 ? 1 : 2;
			} else {
				return;
			}
		}
		if (panel_drag) {
			float v = panel_drag_p0 +
				  (ty - panel_drag_y0) / 190.0f;

			if (v < 0)
				v = 0;
			if (v > 1)
				v = 1;
			panel_p = v;
			force_full = 1;
			return;
		}
		if (panel_slider >= 0) {
			panel_slider_set(panel_slider, ty);
			return;
		}
		return;
	}
	if (panel_pending && !panel_drag) {
		if (ty - panel_down_y > 8) {
			panel_drag = 1;
			panel_pending = 0;
			panel_drag_y0 = panel_down_y;
			panel_drag_p0 = 0;
			panel_mode = panel_down_x < W / 2 ? 1 : 2;
		} else {
			return;
		}
	}
	if (panel_drag) {
		float v = panel_drag_p0 + (ty - panel_drag_y0) / 190.0f;

		if (v < 0)
			v = 0;
		if (v > 1)
			v = 1;
		panel_p = v;
		return;
	}
	if (home_gesture_pending) {
		int dx = tx - home_down_x;
		int dy = ty - home_down_y;

		if (abs(dx) > 10 && abs(dx) > abs(dy) &&
		    home_page_count() > 1) {
			home_gesture_pending = 0;
			home_swipe = 1;
			pressed_app = -1;
		} else if (dy > 10) {
			home_gesture_pending = 0;
			pressed_app = -1;
			panel_pending = 0;
			panel_drag = 1;
			panel_drag_p0 = 0;
			panel_drag_y0 = home_down_y;
			panel_mode = home_down_x < W / 2 ? 1 : 2;
			panel_p = (ty - home_down_y) / 190.0f;
			if (panel_p > 1)
				panel_p = 1;
			force_full = 1;
			return;
		} else if (dy < -10) {
			home_gesture_pending = 0;
			pressed_app = -1;
			drawer_drag = 1;
			drawer_drag_p0 = 0;
			drawer_drag_y0 = home_down_y;
			drawer_p = (home_down_y - ty) / (float)(H * 0.55f);
			if (drawer_p > 1)
				drawer_p = 1;
			force_full = 1;
			return;
		} else {
			return;
		}
	}
	if (home_swipe) {
		float p = home_drag_p0 - (tx - home_down_x) / (float)W;
		float max = (float)(home_page_count() - 1);

		if (p < 0)
			p = 0;
		if (p > max)
			p = max;
		home_page_p = p;
		force_full = 1;
		return;
	}
	/* the home volume pill */
	if (vol_hud_a > 0.01f && tx >= 288 && tx <= 316 &&
	    ty >= 148 && ty <= 344)
		vol_target_set((344 - ty) * 100.0f / 196.0f);
}

static void panel_touch_up(void)
{
	int launch = pressed_app;

	if (getenv("A130_TDBG"))
		fprintf(stderr, "panel release p=%.2f drag=%d\n",
			panel_p, panel_drag);
	if (power_menu_open || info_open)
		return;
	if (locked) {
		if (locked_touch_down && locked_y0 - panel_down_y > 55) {
			locked = 0;
			force_full = 1;
		}
		locked_touch_down = 0;
		return;
	}
	if (drawer_pressed >= 0) {
		int app = drawer_pressed;

		drawer_pressed = -1;
		drawer_press_moved = 0;
		drawer_open = 0;
		drawer_p = 0;
		drawer_scroll = 0;
		force_full = 1;
		launch_app(&apps[app]);
		return;
	}
	if (drawer_drag) {
		drawer_open = drawer_p > 0.5f;
		drawer_drag = 0;
		force_full = 1;
		return;
	}
	if (drawer_scroll_drag) {
		drawer_scroll_drag = 0;
		return;
	}
	if (panel_mode == 1 && notif_drag_index >= 0) {
		struct NotifLayout *l = &notif_layout[notif_drag_index];

		if (fabsf(notif_drag_dx) > 50.0f) {
			if (l->standalone)
				notif_remove_key(notif_press_key);
			else
				notif_remove_id(l->notif_id);
		} else if (!notif_press_moved && l->group_count > 1) {
			notif_expanded_toggle(notif_press_key);
		}
		notif_drag_index = -1;
		notif_drag_dx = 0;
		force_full = 1;
		return;
	}
	if (panel_drag) {
		/* a short drag should not flip the panel the other way */
		if (panel_drag_p0 > 0.5f)
			panel_open = panel_p > 0.4f;
		else
			panel_open = panel_p > 0.6f;
		panel_drag = 0;
		panel_pending = 0;
		panel_slider = -1;
		pressed_app = -1;
		force_full = 1;
		return;
	}
	if (home_swipe) {
		int page = (int)(home_page_p + 0.5f);

		if (page < 0)
			page = 0;
		if (page >= home_page_count())
			page = home_page_count() - 1;
		home_page_target = page;
		home_swipe = 0;
		force_full = 1;
		return;
	}
	panel_pending = 0;
	panel_slider = -1;
	pressed_app = -1;
	home_gesture_pending = 0;
	if (launch >= 0 && launch < napps) {
		launch_app(&apps[launch]);
		ui_dirty = 1;
	}
}

static void panel_update(float dt)
{
	float target, d;
	int anim = 0;

	if (panel_mode != 2 || panel_p < 0.01f) {
		/* not on screen: settle without animating */
		for (int i = 0; i < NQC; i++) {
			qc[i].fill = qc[i].on ? 1.0f : 0.0f;
			qc[i].fill_v = qc[i].surf = qc[i].surf_v = 0;
		}
		qc_anim = 0;
	} else for (int i = 0; i < NQC; i++) {
		QcTile *t = &qc[i];
		float target;

		if (t->kind == QT_SLIDER || t->kind == QT_BAR)
			continue;
		target = t->on ? 1.0f : 0.0f;
		if (fabsf(t->fill - target) < 0.0005f &&
		    fabsf(t->fill_v) < 0.005f && fabsf(t->surf) < 0.05f &&
		    fabsf(t->surf_v) < 0.5f) {
			t->fill = target;
			t->fill_v = t->surf = t->surf_v = 0;
			continue;
		}
		/* the level snaps over in ~0.1 s; the surface rings longer */
		liquid_spring(&t->fill_v, &t->fill, target, 1600.0f, 0.9f, dt);
		{
			float st = t->fill_v * t->h * 0.03f;

			if (st > 14.0f) st = 14.0f;
			if (st < -14.0f) st = -14.0f;
			liquid_spring(&t->surf_v, &t->surf, st, 340.0f, 0.2f,
				      dt);
		}
		t->ptime += dt;
		anim = 1;
	}
	tile_phase += dt * 15.0f;
	liquid_clock += dt;
	if (panel_mode == 2 && panel_p >= 0.01f) {
		qc_anim = anim;
		/* the slider surface bells after a change: keep its tile
		 * repainted so the ripple is visible */
		if (panel_slider < 0 && panel_dirty_tile < 0) {
			if (bright_amp > 0)
				panel_dirty_tile = 2;
			else if (wave_amp > 0)
				panel_dirty_tile = 3;
		}
	}

	if (!drawer_drag) {
		float dtar = drawer_open ? 1.0f : 0.0f;
		float dd = dtar - drawer_p;

		drawer_p += dd * fminf(1.0f, dt * 14.0f);
		if (fabsf(dd) < 0.003f)
			drawer_p = dtar;
	}
	{
		float ptar = (float)home_page_target;
		float pd = ptar - home_page_p;

		home_page_p += pd * fminf(1.0f, dt * 14.0f);
		if (fabsf(pd) < 0.003f)
			home_page_p = ptar;
	}

	if (panel_drag)
		return;
	target = panel_open ? 1.0f : 0.0f;
	d = target - panel_p;
	panel_p += d * fminf(1.0f, dt * 14.0f);
	if (fabsf(d) < 0.003f)
		panel_p = target;
	if (panel_p <= 0.001f && !panel_pending && !panel_drag) {
		panel_p = 0;
		panel_mode = 0;
		panel_dirty_tile = -1;
	}
}

static int touch_was_down;

static void touch_event(int down, int tx, int ty)
{
	if (getenv("A130_TDBG")) {
		static int lt = -1;

		if (down != lt)
			fprintf(stderr, "touch %s %d,%d raw %d,%d\n",
				down ? "down" : "up", tx, ty,
				touch_x, touch_y);
		lt = down;
	}
	if (down && !touch_was_down)
		panel_touch_down(tx, ty);
	else if (down)
		panel_touch_move(tx, ty);
	else if (!down && touch_was_down)
		panel_touch_up();
	touch_was_down = down;
	force_full = 1;
}

#define BITTEST(bits, n) \
	((bits)[(n) / (8 * sizeof(unsigned long))] & \
	 (1UL << ((n) % (8 * sizeof(unsigned long)))))

static void input_init(void)
{
	glob_t g;
	unsigned long evbits[8], absbits[8], keybits[8];

	if (glob("/dev/input/event*", 0, NULL, &g))
		return;
	for (size_t i = 0; i < g.gl_pathc && nev < 4; i++) {
		int fd = open(g.gl_pathv[i], O_RDONLY | O_NONBLOCK);
		struct input_absinfo ai;

		if (fd < 0)
			continue;
		memset(evbits, 0, sizeof(evbits));
		memset(absbits, 0, sizeof(absbits));
		memset(keybits, 0, sizeof(keybits));
		ioctl(fd, EVIOCGBIT(0, sizeof(evbits)), evbits);
		ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(absbits)), absbits);
		ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keybits)), keybits);
		if (BITTEST(evbits, EV_ABS) &&
		    (BITTEST(absbits, ABS_X) || BITTEST(absbits, ABS_MT_POSITION_X))) {
			if (!ioctl(fd, EVIOCGABS(ABS_X), &ai)) {
				abs_minx = ai.minimum;
				abs_maxx = ai.maximum;
			}
			if (!ioctl(fd, EVIOCGABS(ABS_Y), &ai)) {
				abs_miny = ai.minimum;
				abs_maxy = ai.maximum;
			}
			evfds[nev++] = fd;
		} else if (BITTEST(evbits, EV_KEY) &&
			   (BITTEST(keybits, KEY_VOLUMEUP) ||
			    BITTEST(keybits, KEY_VOLUMEDOWN))) {
			evfds[nev++] = fd;
		} else {
			close(fd);
		}
	}
	globfree(&g);
}

static void input_handle(const struct input_event *ev)
{
	int tx = 0, ty = 0;
	int have_xy = abs_maxx > abs_minx && abs_maxy > abs_miny;

	if (have_xy) {
		tx = (touch_x - abs_minx) * W / (abs_maxx - abs_minx);
		ty = (touch_y - abs_miny) * H / (abs_maxy - abs_miny);
	}
	if (ev->type == EV_ABS) {
		if (ev->code == ABS_X || ev->code == ABS_MT_POSITION_X)
			touch_x = ev->value;
		if (ev->code == ABS_Y || ev->code == ABS_MT_POSITION_Y)
			touch_y = ev->value;
		if (ev->code == ABS_MT_TRACKING_ID)
			touch_down = ev->value >= 0;
		if (ev->code == ABS_PRESSURE)
			touch_down = ev->value > 0;
		if (have_xy) {
			tx = (touch_x - abs_minx) * W / (abs_maxx - abs_minx);
			ty = (touch_y - abs_miny) * H / (abs_maxy - abs_miny);
			touch_event(touch_down, tx, ty);
		}
	} else if (ev->type == EV_KEY) {
		if (ev->code == BTN_TOUCH) {
			touch_down = ev->value;
			if (have_xy)
				touch_event(touch_down, tx, ty);
		} else if (ev->code == KEY_VOLUMEUP && ev->value) {
			/* the bar must be visible while the level glides */
			vol_hud_a = 1.0f;
			vol_target_set(vol_target + 5);
		} else if (ev->code == KEY_VOLUMEDOWN && ev->value) {
			vol_hud_a = 1.0f;
			vol_target_set(vol_target - 5);
		}
	}
}

static void input_poll(void)
{
	struct pollfd p[4];
	struct input_event ev;

	for (int i = 0; i < nev; i++) {
		p[i].fd = evfds[i];
		p[i].events = POLLIN;
		p[i].revents = 0;
	}
	if (!nev || poll(p, nev, 0) <= 0)
		return;
	for (int i = 0; i < nev; i++) {
		if (!(p[i].revents & POLLIN))
			continue;
		while (read(p[i].fd, &ev, sizeof(ev)) == sizeof(ev))
			input_handle(&ev);
	}
}

/* bouncing liquid fill over a frosted glass pill */
static void slider_draw(void)
{
	float x = 291, y = 150, w = 23, h = 190;
	float ix = 294, iy = 153, iw = 17, ih = 184;
	float def = slider_def;
	float py = y - (def > 0 ? def : 0);
	float ph = h + fabsf(def);
	float icy = iy + (py - y);
	float ich = ih + (ph - h);
	float bottom = icy + ich;
	float top = bottom - ich * vol / 100.0f;
	float bulge = wave_amp * wave_dir;
	float rb = 8.0f;
	float flat_bottom = bottom - rb;
	float body_bottom = top < flat_bottom ? flat_bottom : bottom;
	static Mesh m;
	int N = 20;

	float ha = vol_hud_a;

	glass_panel(x, py, w, ph, 11.5f, 5, 4.0f, 0.62f * ha, 0.18f * ha);

	/* rounded bottom, then the body over it (no cap at the top: the
	 * wave itself is the top edge of the fill) */
	if (top < flat_bottom)
		solid_round(ix, bottom - 2 * rb, iw, 2 * rb, rb,
			    0.95f, 0.95f, 0.98f, 0.92f * ha);
	m_reset(&m);
	for (int i = 0; i < N; i++) {
		float u0 = i / (float)N, u1 = (i + 1) / (float)N;
		float x0 = ix + iw * u0;
		float x1 = ix + iw * u1;
		float y0 = liquid_y(top, x0, ix, ix + iw, 0.5f, bulge,
				    liquid_clock);
		float y1 = liquid_y(top, x1, ix, ix + iw, 0.5f, bulge,
				    liquid_clock);

		if (y0 < icy)
			y0 = icy;
		if (y1 < icy)
			y1 = icy;
		m_tri(&m, x0, y0, 0, 0, x1, y1, 0, 0,
		      x1, body_bottom, 0, 0, 0.95f, 0.95f, 0.98f, 0.92f * ha);
		m_tri(&m, x0, y0, 0, 0, x1, body_bottom, 0, 0,
		      x0, body_bottom, 0, 0, 0.95f, 0.95f, 0.98f, 0.92f * ha);
	}
	glDisable(GL_TEXTURE_2D);
	if (top < bottom)
		m_draw(&m, GL_TRIANGLES, 0);

	/* the crest, a standing wave across the bar */
	if (fabsf(bulge) > 0.1f) {
		m_reset(&m);
		for (int i = 0; i <= N; i++) {
			float u = i / (float)N;
			float xx = ix + iw * u;
			float yy = liquid_y(top, xx, ix, ix + iw, 0.5f,
					    bulge, liquid_clock);

			if (yy < icy)
				yy = icy;
			m_push(&m, xx, yy, 0, 0, 1, 1, 1, 0.95f * ha);
		}
		glLineWidth(1.0f);
		m_draw(&m, GL_LINE_STRIP, 0);
	}

	/* just the percentage, beside the bar */
	pct_draw();
}




/* ---- panel drawing ------------------------------------------------------ */

/* one rectangle of the panel (used when only a widget changed) */
static void panel_region(float x, float y, float w, float h)
{
	GLuint tex = glass_bg_tex ? glass_bg_tex :
		(wallpaper_blur ? wallpaper_blur : wallpaper);
	float s = glass_bg_tex ? glass_bg_scale : (float)TEX;

	texture_quad_s(tex, x, y, w, h, 1.0f, s);
}

static void panel_background(float p)
{
	GLuint tex = glass_bg_tex ? glass_bg_tex :
		(wallpaper_blur ? wallpaper_blur : wallpaper);
	float s = glass_bg_tex ? glass_bg_scale : (float)TEX;

	texture_quad_s(tex, 0, 0, W, H, p, s);
}

static void arc_stroke(float cx, float cy, float r, float a0, float a1,
		       float wid, float cr, float cg, float cb, float ca)
{
	float px = cx + cosf(a0) * r, py = cy + sinf(a0) * r;

	for (int i = 1; i <= 10; i++) {
		float a = a0 + (a1 - a0) * i / 10.0f;
		float x = cx + cosf(a) * r, y = cy + sinf(a) * r;

		thick_line(px, py, x, y, wid, cr, cg, cb, ca);
		px = x;
		py = y;
	}
}

static void qc_icon(int icon, float cx, float cy, float s,
		    float cr, float cg, float cb, float ca)
{
	float u = s / 12.0f;

	switch (icon) {
	case QI_WIFI:
		circle(cx, cy + 4 * u, 1.4f * u, cr, cg, cb, ca);
		arc_stroke(cx, cy + 4 * u, 5 * u, -2.5f, -0.65f, 1.3f * u,
			   cr, cg, cb, ca);
		arc_stroke(cx, cy + 4 * u, 9 * u, -2.5f, -0.65f, 1.3f * u,
			   cr, cg, cb, ca);
		break;
	case QI_BT:
		thick_line(cx, cy - 6 * u, cx, cy + 6 * u, 1.4f * u, cr, cg, cb, ca);
		thick_line(cx, cy - 6 * u, cx + 5 * u, cy - 2 * u, 1.4f * u, cr, cg, cb, ca);
		thick_line(cx + 5 * u, cy - 2 * u, cx - 4 * u, cy + 3 * u, 1.4f * u, cr, cg, cb, ca);
		thick_line(cx, cy + 6 * u, cx + 5 * u, cy + 2 * u, 1.4f * u, cr, cg, cb, ca);
		thick_line(cx + 5 * u, cy + 2 * u, cx - 4 * u, cy - 3 * u, 1.4f * u, cr, cg, cb, ca);
		break;
	case QI_SIG:
		for (int i = 0; i < 4; i++) {
			float h = (3 + i * 2.5f) * u;

			solid_round(cx - 6 * u + i * 4 * u, cy + 6 * u - h,
				    2.5f * u, h, 0.6f * u, cr, cg, cb, ca);
		}
		break;
	case QI_SILENT:
		solid_round(cx - 4 * u, cy - 5 * u, 8 * u, 8 * u, 4 * u,
			    cr, cg, cb, ca);
		solid_round(cx - 6 * u, cy + 3 * u, 12 * u, 2 * u, 1 * u,
			    cr, cg, cb, ca);
		circle(cx, cy + 6 * u, 1.5f * u, cr, cg, cb, ca);
		thick_line(cx - 7 * u, cy - 7 * u, cx + 7 * u, cy + 7 * u,
			   1.6f * u, 0.10f, 0.07f, 0.09f, 0.95f);
		break;
	case QI_ROT:
		arc_stroke(cx, cy, 5.5f * u, -0.2f, 4.4f, 1.4f * u, cr, cg, cb, ca);
		thick_line(cx + 4 * u, cy - 5 * u, cx + 6 * u, cy - 3 * u,
			   1.4f * u, cr, cg, cb, ca);
		thick_line(cx + 6 * u, cy - 3 * u, cx + 3 * u, cy - 2 * u,
			   1.4f * u, cr, cg, cb, ca);
		break;
	case QI_REC:
		arc_stroke(cx, cy, 6 * u, 0, 2 * M_PI, 1.5f * u, cr, cg, cb, ca);
		circle(cx, cy, 2.5f * u, cr, cg, cb, ca);
		break;
	case QI_DESK:
		thick_line(cx - 7 * u, cy - 5 * u, cx + 7 * u, cy - 5 * u,
			   1.4f * u, cr, cg, cb, ca);
		thick_line(cx - 7 * u, cy - 5 * u, cx - 7 * u, cy + 3 * u,
			   1.4f * u, cr, cg, cb, ca);
		thick_line(cx + 7 * u, cy - 5 * u, cx + 7 * u, cy + 3 * u,
			   1.4f * u, cr, cg, cb, ca);
		thick_line(cx - 7 * u, cy + 3 * u, cx + 7 * u, cy + 3 * u,
			   1.4f * u, cr, cg, cb, ca);
		thick_line(cx, cy + 3 * u, cx, cy + 6 * u, 1.4f * u, cr, cg, cb, ca);
		thick_line(cx - 3 * u, cy + 6 * u, cx + 3 * u, cy + 6 * u,
			   1.4f * u, cr, cg, cb, ca);
		break;
	case QI_SUN:
		circle(cx, cy, 3.5f * u, cr, cg, cb, ca);
		for (int i = 0; i < 8; i++) {
			float a = i * M_PI / 4;

			thick_line(cx + cosf(a) * 5.5f * u, cy + sinf(a) * 5.5f * u,
				   cx + cosf(a) * 8 * u, cy + sinf(a) * 8 * u,
				   1.3f * u, cr, cg, cb, ca);
		}
		break;
	case QI_SPK:
		solid_round(cx - 6 * u, cy - 3 * u, 4 * u, 6 * u, 1 * u,
			    cr, cg, cb, ca);
		thick_line(cx - 2 * u, cy - 3 * u, cx + 3 * u, cy - 6 * u,
			   1.5f * u, cr, cg, cb, ca);
		thick_line(cx + 3 * u, cy - 6 * u, cx + 3 * u, cy + 6 * u,
			   1.5f * u, cr, cg, cb, ca);
		thick_line(cx - 2 * u, cy + 3 * u, cx + 3 * u, cy + 6 * u,
			   1.5f * u, cr, cg, cb, ca);
		arc_stroke(cx + 4 * u, cy, 4 * u, -0.8f, 0.8f, 1.2f * u,
			   cr, cg, cb, ca);
		arc_stroke(cx + 4 * u, cy, 7 * u, -0.8f, 0.8f, 1.2f * u,
			   cr, cg, cb, ca);
		break;
	case QI_GEAR:
		circle(cx, cy, 5 * u, cr, cg, cb, ca);
		circle(cx, cy, 2.5f * u, 0.08f, 0.07f, 0.12f, 0.95f);
		for (int i = 0; i < 6; i++) {
			float a = i * M_PI / 3;

			thick_line(cx + cosf(a) * 5 * u, cy + sinf(a) * 5 * u,
				   cx + cosf(a) * 7.5f * u,
				   cy + sinf(a) * 7.5f * u,
				   1.6f * u, cr, cg, cb, ca);
		}
		break;
	case QI_POWER:
		arc_stroke(cx, cy, 5.5f * u, -M_PI * 0.3f, M_PI * 1.3f,
			   1.5f * u, cr, cg, cb, ca);
		thick_line(cx, cy - 8 * u, cx, cy, 1.5f * u, cr, cg, cb, ca);
		break;
	case QI_FLASH:
		solid_round(cx - 2.7f * u, cy - 1 * u, 5.4f * u, 8 * u,
			    1.5f * u, cr, cg, cb, ca);
		solid_round(cx - 4.5f * u, cy - 7 * u, 9 * u, 4.5f * u,
			    1.2f * u, cr, cg, cb, ca);
		for (int i = 0; i < 3; i++) {
			float a = -M_PI * 0.75f + i * M_PI * 0.25f;

			thick_line(cx + cosf(a) * 5.5f * u,
				   cy - 7 * u + sinf(a) * 5.5f * u,
				   cx + cosf(a) * 8.5f * u,
				   cy - 7 * u + sinf(a) * 8.5f * u,
				   1.1f * u, cr, cg, cb, ca);
		}
		break;
	case QI_BATT:
		thick_line(cx - 7 * u, cy - 3 * u, cx + 5 * u, cy - 3 * u,
			   1.2f * u, cr, cg, cb, ca);
		thick_line(cx - 7 * u, cy - 3 * u, cx - 7 * u, cy + 3 * u,
			   1.2f * u, cr, cg, cb, ca);
		thick_line(cx - 7 * u, cy + 3 * u, cx + 5 * u, cy + 3 * u,
			   1.2f * u, cr, cg, cb, ca);
		thick_line(cx + 5 * u, cy - 3 * u, cx + 5 * u, cy + 3 * u,
			   1.2f * u, cr, cg, cb, ca);
		thick_line(cx + 6 * u, cy - 1.5f * u, cx + 8 * u, cy - 1.5f * u,
			   1.4f * u, cr, cg, cb, ca);
		thick_line(cx + 8 * u, cy - 1.5f * u, cx + 8 * u, cy + 1.5f * u,
			   1.4f * u, cr, cg, cb, ca);
		break;
	}
}

static void qc_tile_draw(QcTile *t, float a, float slide)
{
	float x = t->x, y = t->y + slide, w = t->w, h = t->h;
	float rad = t->kind == QT_SLIDER ? 14 :
		    (t->kind == QT_WIDE ? h * 0.5f : 14);
	char b[32];

	if (t->kind == QT_BAR) {
		float fill;

		glass_panel(x, y, w, h, h * 0.5f, 3, 2.0f,
			    0.50f * a, 0.14f * a);
		solid_round(x + 2, y + 2, w - 4, h - 4, (h - 4) * 0.5f,
			    0.06f, 0.06f, 0.10f, 0.75f * a);
		fill = (w - 4) * bat_cache / 100.0f;
		if (fill > 4)
			solid_round(x + 2, y + 2, fill, h - 4,
				    (h - 4) * 0.5f, 0.52f, 0.82f,
				    0.58f, 0.90f * a);
		snprintf(b, sizeof(b), "Battery %d%%", bat_cache);
		text_draw(&f_ui, 8, x + w / 2, y + h - 9, b,
			  1, 1, 1, 0.95f, 1, 1);
		return;
	}

	if (t->kind == QT_SLIDER) {
		float val = (t->value == QV_BRIGHT ? bright_pct : vol);
		float v = val / 100.0f;
		float fh = (h - 10) * v;
		float cr = t->value == QV_BRIGHT ? 1.0f : 0.80f;
		float cg = t->value == QV_BRIGHT ? 0.93f : 0.74f;
		float cb = t->value == QV_BRIGHT ? 0.72f : 1.0f;

		glass_panel(x, y, w, h, 14, 4, 3.0f, 0.55f * a, 0.18f * a);
		solid_round(x + 3, y + 3, w - 6, h - 6, 11,
			    0.05f, 0.05f, 0.09f, 0.78f * a);
		if (fh > 2)
			liquid_round(x + 3, y + 3, w - 6, h - 6, 11, v,
				     t->value == QV_BRIGHT ?
				     bright_amp * bright_dir :
				     wave_amp * wave_dir,
				     liquid_clock, 0.5f,
				     cr, cg, cb, 0.88f * a);
		circle(x + w / 2, y + h - 20, 11,
		       0.06f, 0.05f, 0.09f, 0.55f * a);
		qc_icon(t->icon, x + w / 2, y + h - 20, 15,
			1, 1, 1, 0.95f * a);
		snprintf(b, sizeof(b), "%d", (int)(val + 0.5f));
		text_draw(&f_ui, 8, x + w / 2, y + 14, b,
			  1, 1, 1, 0.95f, 1, 0);
		return;
	}

	glass_panel(x, y, w, h, rad, 4, 2.5f, 0.55f * a, 0.16f * a);
	{
		float fr, fg, fb, fa, tr, tg, tb;

		if (t->on) {
			fr = 0.76f; fg = 0.70f; fb = 1.0f; fa = 0.92f * a;
			tr = 0.10f; tg = 0.08f; tb = 0.16f;
		} else {
			fr = 0.07f; fg = 0.06f; fb = 0.11f; fa = 0.80f * a;
			tr = 1.0f; tg = 1.0f; tb = 1.0f;
		}
		solid_round(x + 1, y + 1, w - 2, h - 2,
			    rad > 2 ? rad - 1 : rad, fr, fg, fb, fa);
		if (t->fill > 0.001f)
			liquid_round(x + 1, y + 1, w - 2, h - 2,
				     rad > 2 ? rad - 1 : rad, t->fill,
				     t->surf, t->ptime, t->centre,
				     0.76f, 0.70f, 1.0f, 0.92f * a);
		if (t->kind == QT_WIDE) {
			const char *sub = t->sub;

			if (t->icon == QI_WIFI)
				sub = wifi_label();
			else if (t->icon == QI_BT)
				sub = bt_label();
			qc_icon(t->icon, x + 20, y + h / 2, 16,
				tr, tg, tb, 0.95f);
			text_draw(&f_ui, 9, x + 38, y + h / 2 + 2,
				  t->label, tr, tg, tb, 0.98f, 0, 0);
			if (sub)
				text_draw(&f_ui, 7, x + 38,
					  y + h / 2 + 12, sub,
					  tr, tg, tb, 0.65f, 0, 0);
		} else {
			qc_icon(t->icon, x + w / 2, y + 22, 18,
				tr, tg, tb, 0.95f);
			text_draw(&f_ui, 7, x + w / 2, y + h - 8,
				  t->label, tr, tg, tb, 0.90f, 1, 0);
		}
	}
}

static void qc_draw(float p)
{
	float a = p;
	float slide = (1 - p) * 8;

	text_alpha = p;
	for (int i = 0; i < NQC; i++)
		qc_tile_draw(&qc[i], a, slide);

	/* top-right settings / power */
	for (int i = 0; i < 2; i++) {
		float cx = i ? 280 : 240, cy = 42;

		glass_panel(cx - 15, cy - 15, 30, 30, 15, 3, 2.0f,
			    0.50f * a, 0.18f * a);
		solid_round(cx - 14, cy - 14, 28, 28, 14,
			    0.06f, 0.05f, 0.10f, 0.80f * a);
		qc_icon(i ? QI_POWER : QI_GEAR, cx, cy, 17,
			1, 1, 1, 0.95f * a);
	}
}

/* ---- notifications ------------------------------------------------------
 * The model, grouping and low-battery policy are ported from Denial:
 *   packages/denial_flutter_sdk/lib/src/models/desktop_notification.dart
 *   packages/denial_flutter_sdk/lib/src/state/desktop_notifications_state.dart
 *   packages/denial_flutter_sdk/lib/src/state/desktop_notification_reducer.dart
 *   plugins/denial_desktop/lib/src/state/low_battery_notifications.dart
 * On the Backflip there is no D-Bus notification daemon, so shell-owned
 * battery alerts and a small local notification list stand in for it. */
#define MAX_NOTIFS 16
enum { NOTIF_LOW = 0, NOTIF_NORMAL = 1, NOTIF_CRITICAL = 2 };

typedef struct {
	int active;
	int id;
	char app[32];
	char title[96];
	char body[160];
	char group[64];
	time_t when;
	int urgency;
	int clearable;
	int unread;
	int glyph;      /* -1: use the matching .desktop app, else 6 = battery */
	float cr, cg, cb;
} Notif;

static Notif notifs[MAX_NOTIFS];
static int notif_next_id = 1;
static char notif_expanded[8][64];
static int notif_expanded_n;
static char notif_seen_keys[MAX_NOTIF_LAYOUT][64];
static int notif_seen_n;

static int notif_group_key(const Notif *n, char *out, size_t out_n)
{
	if (n->group[0])
		snprintf(out, out_n, "%s", n->group);
	else
		snprintf(out, out_n, "#%d", n->id);
	return 0;
}

static int notif_expanded_has(const char *key)
{
	for (int i = 0; i < notif_expanded_n; i++)
		if (!strcmp(notif_expanded[i], key))
			return 1;
	return 0;
}

static void notif_expanded_toggle(const char *key)
{
	for (int i = 0; i < notif_expanded_n; i++)
		if (!strcmp(notif_expanded[i], key)) {
			memmove(notif_expanded[i], notif_expanded[notif_expanded_n - 1],
				sizeof(notif_expanded[0]));
			notif_expanded_n--;
			return;
		}
	if (notif_expanded_n < 8)
		snprintf(notif_expanded[notif_expanded_n++],
			 sizeof(notif_expanded[0]), "%s", key);
}

/* DesktopNotificationReducer::apply for the active list, newest first. */
static int notif_add(int id, const char *app, int glyph, float cr, float cg,
		     float cb, const char *title, const char *body,
		     const char *group, int urgency, time_t when)
{
	int found = -1;

	if (id > 0) {
		for (int i = 0; i < MAX_NOTIFS; i++)
			if (notifs[i].active && notifs[i].id == id) {
				found = i;
				break;
			}
	}
	if (found < 0) {
		for (int i = 0; i < MAX_NOTIFS; i++)
			if (!notifs[i].active) {
				found = i;
				break;
			}
		if (found < 0)
			found = MAX_NOTIFS - 1;
		memmove(&notifs[1], &notifs[0],
			(size_t)(MAX_NOTIFS - 1) * sizeof(notifs[0]));
		memset(&notifs[0], 0, sizeof(notifs[0]));
		found = 0;
		if (id <= 0)
			id = notif_next_id++;
		else if (id >= notif_next_id)
			notif_next_id = id + 1;
	}
	Notif *n = &notifs[found];

	n->active = 1;
	n->id = id;
	snprintf(n->app, sizeof(n->app), "%s", app ? app : "");
	snprintf(n->title, sizeof(n->title), "%s", title ? title : "");
	snprintf(n->body, sizeof(n->body), "%s", body ? body : "");
	snprintf(n->group, sizeof(n->group), "%s", group ? group : "");
	n->when = when ? when : time(NULL);
	n->urgency = urgency;
	n->clearable = 1;
	n->unread = 1;
	n->glyph = glyph;
	n->cr = cr; n->cg = cg; n->cb = cb;
	return id;
}

static int notif_remove_id(int id)
{
	for (int i = 0; i < MAX_NOTIFS; i++)
		if (notifs[i].active && notifs[i].id == id) {
			notifs[i].active = 0;
			return 1;
		}
	return 0;
}

static void notif_remove_key(const char *key)
{
	for (int i = 0; i < MAX_NOTIFS; i++)
		if (notifs[i].active) {
			char k[64];

			notif_group_key(&notifs[i], k, sizeof(k));
			if (!strcmp(k, key))
				notifs[i].active = 0;
		}
}

static void notif_clear_all(void)
{
	for (int i = 0; i < MAX_NOTIFS; i++)
		notifs[i].active = 0;
	notif_expanded_n = 0;
}

static int notif_count(void)
{
	int n = 0;

	for (int i = 0; i < MAX_NOTIFS; i++)
		if (notifs[i].active)
			n++;
	return n;
}

static int notif_lookup_app(const char *name)
{
	for (int i = 0; i < napps; i++)
		if (!strcasecmp(apps[i].name, name))
			return i;
	return -1;
}

static void notif_format_time(time_t t, char *out, size_t out_n)
{
	time_t now = time(NULL);
	struct tm a, b;

	if (!t) {
		out[0] = 0;
		return;
	}
	localtime_r(&t, &a);
	localtime_r(&now, &b);
	if (a.tm_year == b.tm_year && a.tm_yday == b.tm_yday)
		strftime(out, out_n, "%H:%M", &a);
	else
		strftime(out, out_n, "%b %-d", &a);
}

static void notif_seed_demo(void)
{
	time_t now = time(NULL);

	notif_add(1, "Telegram", -1, 0.18f, 0.55f, 0.95f, "Cheip",
		  "build finished in 12.4 s", "", NOTIF_NORMAL, now - 5);
	notif_add(2, "Messages", -1, 0.15f, 0.75f, 0.30f, "Anna",
		  "see you at 8", "", NOTIF_NORMAL, now - 120);
}

static int low_battery_id;

/* LowBatteryWarningTracker and LowBatteryNotificationCoordinator. */
static int low_battery_update(int capacity, int charging)
{
	static const int thresholds[5] = { 20, 15, 10, 5, 1 };
	static int consumed[5];
	int threshold = 0, index = -1, changed = 0;

	if (capacity < 0)
		return 0;
	for (int i = 0; i < 5; i++)
		if (capacity > thresholds[i])
			consumed[i] = 0;
	if (charging || capacity > thresholds[0]) {
		if (low_battery_id) {
			changed = notif_remove_id(low_battery_id);
			low_battery_id = 0;
		}
		return changed;
	}
	for (int i = 4; i >= 0; i--)
		if (capacity <= thresholds[i]) {
			threshold = thresholds[i];
			break;
		}
	for (int i = 0; i < 5; i++)
		if (thresholds[i] == threshold)
			index = i;
	if (index < 0 || consumed[index])
		return 0;
	for (int i = 0; i < 5; i++)
		if (thresholds[i] >= threshold)
			consumed[i] = 1;
	{
		char body[96];
		const char *title = threshold <= 10 ? "Critical battery" : "Low battery";

		snprintf(body, sizeof(body),
			 "Battery is at %d%%. Connect a charger.", capacity);
		low_battery_id = notif_add(9001, "Battery", 6,
					   0.52f, 0.82f, 0.58f, title, body,
					   "battery", threshold <= 10 ?
					   NOTIF_CRITICAL : NOTIF_LOW,
					   time(NULL));
		changed = 1;
	}
	return changed;
}

/* a colourOS-style notification card (Denial mobile metrics, scaled) */
static void notif_card_draw(float x, float y, float w, float h,
			    const Notif *n, const char *app, int count,
			    float dx, float a)
{
	int appi = notif_lookup_app(n->app);
	int glyph = n->glyph;
	float cr = n->cr, cg = n->cg, cb = n->cb;
	float r = 12;
	char when[32], header[96];

	x += dx;
	if (appi >= 0) {
		cr = apps[appi].cr; cg = apps[appi].cg; cb = apps[appi].cb;
		if (glyph < 0)
			glyph = apps[appi].glyph;
	} else if (glyph < 0) {
		glyph = -1;
	}
	notif_format_time(n->when, when, sizeof(when));
	if (count > 1)
		snprintf(header, sizeof(header), "%s · %d", app, count);
	else
		snprintf(header, sizeof(header), "%s", app);
	glass_panel(x, y, w, h, r, 4, 2.5f, 0.55f * a, 0.16f * a);
	solid_round(x + 1, y + 1, w - 2, h - 2, r - 1,
		    0.07f, 0.06f, 0.11f, 0.80f * a);
	solid_round(x + 10, y + 15, 32, 32, 9, cr, cg, cb, 0.95f * a);
	if (glyph >= 0) {
		icon_glyph(glyph, x + 26, y + 31, 26);
	} else if (app[0]) {
		char initial[2] = { app[0], 0 };

		text_draw(&f_ui, 16, x + 26, y + 37, initial,
			  1, 1, 1, 1, 1, 0);
	}
	text_draw(&f_ui, 8, x + 50, y + 21, header, 1, 1, 1, 0.85f * a, 0, 0);
	text_draw(&f_ui, 9, x + 50, y + 35, n->title, 1, 1, 1, 0.97f * a, 0, 0);
	text_draw(&f_ui, 7, x + 50, y + 49, n->body, 1, 1, 1, 0.62f * a, 0, 0);
	text_draw(&f_ui, 7, x + w - 10, y + 21, when, 1, 1, 1, 0.55f * a, 1, 0);
}

/* the playing-media card */
static void media_card(float x, float y, float w, float h, float a)
{
	float r = 12;
	float track = x + 64, tw = w - 64 - 18;

	glass_panel(x, y, w, h, r, 4, 2.5f, 0.55f * a, 0.16f * a);
	solid_round(x + 1, y + 1, w - 2, h - 2, r - 1,
		    0.07f, 0.06f, 0.11f, 0.80f * a);
	solid_round(x + 12, y + 14, 42, 42, 10, 0.45f, 0.32f, 0.72f,
		    0.95f * a);
	circle(x + 33, y + 35, 9, 0.10f, 0.08f, 0.16f, 0.75f * a);
	tri(x + 30, y + 30, x + 30, y + 40, x + 38, y + 35,
	    1, 1, 1, 0.9f * a);
	text_draw(&f_ui, 9, track, y + 22, "Midnight City", 1, 1, 1,
		  0.97f * a, 0, 0);
	text_draw(&f_ui, 7, track, y + 35, "M83  -  Hurry Up", 1, 1, 1,
		  0.60f * a, 0, 0);
	solid_round(track, y + 46, tw, 3, 1.5f, 0.08f, 0.07f, 0.13f,
		    0.85f * a);
	solid_round(track, y + 46, tw * 0.42f, 3, 1.5f, 0.78f, 0.72f, 1.0f,
		    0.9f * a);
	circle(track + tw * 0.42f, y + 47.5f, 4, 0.92f, 0.90f, 1.0f,
	       0.95f * a);
}

static void notif_draw(float p)
{
	float a = p;
	float cx = W / 2;
	float y = 146;
	const float card_h = 64, gap = 8, cards_bottom = 426;

	text_alpha = p;
	notif_layout_n = 0;
	notif_seen_n = 0;
	if (notif_count() == 0) {
		float cy = 280;

		solid_round(cx - 10, cy - 16, 20, 15, 9, 1, 1, 1, 0.90f * a);
		solid_round(cx - 13, cy - 1, 26, 2.5f, 1.2f, 1, 1, 1, 0.90f * a);
		circle(cx, cy + 4, 2, 1, 1, 1, 0.90f * a);
		text_draw(&f_ui, 9, cx, 310, "No notifications",
			  1, 1, 1, 0.88f, 1, 0);
		return;
	}

	/* Denial groups notifications by groupingKey, newest group first.
	 * An unexpanded group of two or more is one card ("App · N"); tapping
	 * it expands the group. */
	for (int i = 0; i < MAX_NOTIFS; i++) {
		char key[64];
		int members = 0, seen = 0;

		if (!notifs[i].active)
			continue;
		notif_group_key(&notifs[i], key, sizeof(key));
		for (int s = 0; s < notif_seen_n; s++)
			if (!strcmp(notif_seen_keys[s], key))
				seen = 1;
		if (seen)
			continue;
		if (notif_seen_n < MAX_NOTIF_LAYOUT)
			snprintf(notif_seen_keys[notif_seen_n++],
				 sizeof(notif_seen_keys[0]), "%s", key);
		for (int j = i; j < MAX_NOTIFS; j++)
			if (notifs[j].active) {
				char other[64];

				notif_group_key(&notifs[j], other, sizeof(other));
				if (!strcmp(other, key))
					members++;
			}
		{
			int expanded = notif_expanded_has(key);
			int stacked = members > 1 && !expanded;
			int drawn = 0;

			for (int j = i; j < MAX_NOTIFS; j++) {
				char other[64];
				int idx;

				if (!notifs[j].active)
					continue;
				notif_group_key(&notifs[j], other, sizeof(other));
				if (strcmp(other, key))
					continue;
				if (stacked && drawn > 0)
					break;
				if (y + card_h > cards_bottom)
					break;
				idx = notif_layout_n;
				if (notif_layout_n < MAX_NOTIF_LAYOUT) {
					struct NotifLayout *l =
						&notif_layout[notif_layout_n++];

					l->x = 10; l->y = y;
					l->w = W - 20; l->h = card_h;
					l->notif_id = notifs[j].id;
					l->standalone = stacked;
					l->group_count = members;
					snprintf(l->group, sizeof(l->group),
						 "%s", key);
				}
				notif_card_draw(10, y, W - 20, card_h,
						&notifs[j], notifs[j].app,
						stacked ? members : 0,
						idx == notif_drag_index ?
						notif_drag_dx : 0, a);
				y += card_h + gap;
				drawn++;
			}
		}
	}
	if (y + 72 <= cards_bottom)
		media_card(10, y, W - 20, 72, a);
	/* clear-all pill */
	glass_panel(cx - 46, 430, 92, 26, 13, 3, 2.0f, 0.50f * a, 0.16f * a);
	solid_round(cx - 45, 431, 90, 24, 12, 0.08f, 0.07f, 0.12f,
		    0.78f * a);
	text_draw(&f_ui, 8, cx, 447, "Clear all", 1, 1, 1, 0.85f * a, 1, 0);
}

static void gliding_clock_draw(float p, const char *hm, const char *date)
{
	float tpx = 54, tleft = 0, ttop = 42, dpx = 9, dleft = 0, dbase = 104;

	if (panel_mode == 1) {
		tpx = 56; tleft = 22; ttop = 46;
		dpx = 11; dleft = 22; dbase = 120;
	} else if (panel_mode == 2) {
		tpx = 42; tleft = 18; ttop = 28;
		dpx = 9; dleft = 18; dbase = 80;
	}
	{
		float home_w = text_width(&f_light, 54, hm);
		float home_left = W / 2 - home_w / 2;
		float left = home_left + (tleft - home_left) * p;
		float home_base = 42 + font_ascent(&f_light, 54);
		float tbase = ttop + font_ascent(&f_light, tpx);
		float base = home_base + (tbase - home_base) * p;
		float cpx = 54 + (tpx - 54) * p;
		float dw = text_width(&f_ui, 9, date);
		float hdleft = W / 2 - dw / 2;
		float dl = hdleft + (dleft - hdleft) * p;
		float db = 104 + (dbase - 104) * p;

		text_alpha = 1;
		text_draw(&f_light, (int)(cpx + 0.5f), left, base, hm,
			  1, 1, 1, 1, 0, 1);
		text_draw(&f_ui, (int)(9 + (dpx - 9) * p + 0.5f), dl, db, date,
			  0.92f, 0.92f, 0.97f, 0.95f, 0, 1);
	}
}

static void status_bar_draw(void)
{
	char b[8];

	glass_panel(226, 2, 88, 21, 10.5f, 3, 2.0f, 0.46f, 0.15f);
	for (int i = 0; i < 3; i++) {
		float rr = 5 + i * 3;
		float px = 238 + cosf(-M_PI / 4) * rr;
		float py = 16 + sinf(-M_PI / 4) * rr;

		for (int k = 1; k <= 6; k++) {
			float a = -M_PI / 4 + (M_PI / 2) * k / 6;
			float x = 238 + cosf(a) * rr, y = 16 + sinf(a) * rr;

			thick_line(px, py, x, y, 1.4f, 1, 1, 1, 0.9f);
			px = x;
			py = y;
		}
	}
	solid_round(280, 6, 18, 8, 2, 0.9f, 0.9f, 0.95f, 0.95f);
	solid_round(281.5f, 7.5f, 15, 5, 1, 0.15f, 0.15f, 0.2f, 1);
	solid_round(281.5f, 7.5f, 15 * bat_cache / 100.0f, 5, 1,
		    1, 1, 1, 0.95f);
	solid_round(298, 8.5f, 2, 3, 0.5f, 0.9f, 0.9f, 0.95f, 0.9f);
	circle(306, 9, 1.5f, 1, 1, 1, 0.7f);
	circle(310, 9, 1.5f, 1, 1, 1, 0.7f);
	circle(314, 9, 1.5f, 1, 1, 1, 0.7f);
	snprintf(b, sizeof(b), "%d%%", bat_cache);
	text_alpha = 1;
	text_draw(&f_ui, 8, 266, 14, b, 1, 1, 1, 0.90f, 1, 0);
}

/* A130_FPS: the rate the loop is actually running at, as a small HUD */
static void fps_overlay(void)
{
	char str[16];
	float x = 0, w = 0;
	int i;

	if (fps_shown < 0)
		return;
	snprintf(str, sizeof(str), "%d fps", fps_shown);
	if (!ftex) {
		glGenTextures(1, &ftex);
		glBindTexture(GL_TEXTURE_2D, ftex);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	}
	if (fps_dirty || !ftex) {
		static int last = -1;

		if (last != fps_shown || !fbuf[0]) {
			last = fps_shown;
			memset(fbuf, 0, sizeof(fbuf));
			for (i = 0; str[i]; i++)
				w += cg_get(&f_ui, 9, (unsigned char)str[i])->adv;
			x = (FTW - w) * 0.5f;
			for (i = 0; str[i]; i++) {
				CGlyph *g = cg_get(&f_ui, 9, (unsigned char)str[i]);

				if (g->w > 0 && g->h > 0) {
					for (int yy = 0; yy < g->h; yy++)
						for (int xx = 0; xx < g->w; xx++) {
							int dx = (int)(x + g->xo + 0.5f) + xx;
							int dy = 4 + g->yo + yy;
							unsigned char av =
								g->bmp[yy * g->w + xx];
							unsigned char *d;

							if (!av || dx < 0 || dx >= FTW ||
							    dy < 0 || dy >= FTH)
								continue;
							d = &fbuf[(dy * FTW + dx) * 4];
							d[0] = d[1] = d[2] = 255;
							d[3] = av;
						}
					x += g->adv;
				}
			}
			glBindTexture(GL_TEXTURE_2D, ftex);
			glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
			glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, FTW, FTH, 0,
				     GL_RGBA, GL_UNSIGNED_BYTE, fbuf);
		}
		fps_dirty = 0;
	}
	solid_round(158, 1, FTW + 4, FTH + 2, 4, 0.02f, 0.02f, 0.04f, 0.45f);
	{
		static Mesh m;
		float x0 = 160, y0 = 2, x1 = 160 + FTW, y1 = 2 + FTH;

		m_reset(&m);
		m_tri(&m, x0, y0, 0, 0, x1, y0, 1, 0, x1, y1, 1, 1,
		      1, 1, 1, 0.92f);
		m_tri(&m, x0, y0, 0, 0, x1, y1, 1, 1, x0, y1, 0, 1,
		      1, 1, 1, 0.92f);
		glBindTexture(GL_TEXTURE_2D, ftex);
		glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
		glEnable(GL_TEXTURE_2D);
		m_draw(&m, GL_TRIANGLES, 1);
		glDisable(GL_TEXTURE_2D);
	}
}

/* the home layer; chrome is the clock, status bar and charging pill, which
 * are left out when the layer is captured for the panel blur */
static void charging_pill(float x, float y, int bat)
{
	char buf[64];

	glass_panel(x, y, 104, 21, 10.5f, 4, 2.5f, 0.55f, 0.14f);
	solid_round(x + 6, y + 6, 10, 9, 2, 0.9f, 0.9f, 0.95f, 0.9f);
	solid_round(x + 8, y + 8, 6, 5, 1, 0.2f, 0.3f, 0.4f, 1);
	tri(x + 19, y + 5, x + 23, y + 12, x + 20, y + 12,
	    1, 0.85f, 0.2f, 1);
	snprintf(buf, sizeof(buf), "%s %d%%",
		 bat_charging ? "charging" : "discharging", bat);
	text_alpha = 1;
	text_draw(&f_ui, 8, x + 28, y + 15, buf, 0.95f, 0.95f,
		  0.98f, 0.95f, 0, 1);
}

static void home_layer(int chrome, const char *hm, const char *date, int bat)
{
	int pages = home_page_count();
	int active_page = (int)(home_page_p + 0.5f);

	glDisable(GL_DEPTH_TEST);
	glEnable(GL_BLEND);
	glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
	text_layer_begin();
	wallpaper_draw();

	solid_round(-40, 70, 190, 300, 52, 0.20f, 0.28f, 0.48f, 0.06f);
	solid_round(180, 300, 200, 280, 46, 0.20f, 0.28f, 0.48f, 0.05f);

	if (chrome) {
		charging_pill(108, 114, bat);
	}

	if (vol_hud_a > 0.001f)
		slider_draw();

	text_alpha = 1;
	for (int page = 0; page < pages; page++) {
		float xoff = (page - home_page_p) * W;
		int slots = napps - page * APPS_PER_HOME_PAGE;

		if (xoff <= -W || xoff >= W)
			continue;
		if (slots > APPS_PER_HOME_PAGE)
			slots = APPS_PER_HOME_PAGE;
		for (int i = 0; i < slots; i++)
			app_tile_dyn(tile_pos[i][0] + xoff, tile_pos[i][1], 40,
				     &apps[page * APPS_PER_HOME_PAGE + i]);
	}

	if (chrome) {
		status_bar_draw();
		gliding_clock_draw(0, hm, date);
		text_alpha = 1;
		text_draw(&f_ui, 9, 9, 16, hm, 1, 1, 1, 0.95f, 0, 1);
		if (pages > 1) {
			float active_w = 14.0f, dot_w = 5.0f, gap = 4.0f;
			float total = active_w + (pages - 1) * (dot_w + gap);
			float x = (W - total) / 2.0f;

			for (int i = 0; i < pages; i++) {
				float w = i == active_page ? active_w : dot_w;

				solid_round(x, 459, w, 5, 2.5f, 1, 1, 1,
					    i == active_page ? 0.87f : 0.33f);
				x += w + gap;
			}
		}
	}
	text_layer_end();
}

static void drawer_draw(float p)
{
	float slide = (1.0f - p) * 12.0f;

	text_alpha = p;
	text_draw(&f_ui, 16, 18, 46 + slide, "Applications",
		  1, 1, 1, 0.96f, 0, 1);
	for (int idx = 0; idx < napps; idx++) {
		int col = idx % DRAWER_COLS;
		int row = idx / DRAWER_COLS;
		float x = DRAWER_X + col * DRAWER_CELL_W +
			  (DRAWER_CELL_W - 44.0f) / 2.0f;
		float y = DRAWER_Y + row * DRAWER_CELL_H - drawer_scroll + slide;

		if (y + 70 < 50 || y > H + 4)
			continue;
		app_tile_dyn(x, y, 44, &apps[app_alpha[idx]]);
	}
	text_alpha = 1;
}

/* Denial's lock screen: blurred/darkened wallpaper, expanded clock block,
 * power pill and the swipe-up unlock gesture. */
static void lock_layer(const char *hm, const char *date, int bat)
{
	float w, dw;
	const char *prompt = "Swipe up to unlock";
	float pw;

	glDisable(GL_DEPTH_TEST);
	glEnable(GL_BLEND);
	glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
	text_layer_begin();
	text_alpha = 1;
	glass_bg_tex = 0;
	texture_quad_s(wallpaper_blur ? wallpaper_blur : wallpaper,
		       0, 0, W, H, 1.0f, TEX);
	solid_round(-10, -10, W + 20, H + 20, 0,
		    0.02f, 0.01f, 0.04f, 0.45f);

	arc_stroke(W / 2, 158, 7, M_PI, 2 * M_PI, 2.2f, 1, 1, 1, 0.88f);
	solid_round(W / 2 - 9, 158, 18, 13, 3, 1, 1, 1, 0.90f);

	w = text_width(&f_light, 54, hm);
	text_draw(&f_light, 54, (W - w) / 2, 230, hm,
		  1, 1, 1, 1, 0, 1);
	dw = text_width(&f_ui, 11, date);
	text_draw(&f_ui, 11, (W - dw) / 2, 264, date,
		  0.92f, 0.92f, 0.97f, 0.95f, 0, 1);
	charging_pill(108, 280, bat);

	pw = text_width(&f_ui, 8, prompt);
	text_draw(&f_ui, 8, (W - pw) / 2, 430, prompt,
		  1, 1, 1, 0.85f, 0, 1);
	if (vol_hud_a > 0.001f)
		slider_draw();
	text_layer_end();
}

/* Mobile power menu ported from
 * plugins/denial_desktop/lib/src/widgets/session/mobile_power_menu.dart:
 * Lock / Restart Denial / Restart / Power off round buttons on one glass
 * island. All but Lock require a second tap on the same button. */
static void power_menu_draw(void)
{
	static const char *labels[4] = {
		"Lock", "Restart Denial", "Restart", "Power off"
	};
	static const char *notes[4] = {
		NULL, "Tap again to restart Denial",
		"Tap again to restart", "Tap again to power off"
	};

	glDisable(GL_DEPTH_TEST);
	glEnable(GL_BLEND);
	glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
	text_layer_begin();
	text_alpha = 1;
	solid_round(-10, -10, W + 20, H + 20, 0,
		    0.01f, 0.01f, 0.03f, 0.52f);
	glass_bg_tex = 0;
	glass_panel(24, 176, 272, 132, 20, 4, 2.5f, 0.60f, 0.18f);
	solid_round(25, 177, 270, 130, 19,
		    0.07f, 0.06f, 0.11f, 0.82f);

	for (int i = 0; i < 4; i++) {
		float cx, cy, fr, fg, fb, ir, ig, ib;

		power_btn_pos(i, &cx, &cy);
		if (power_armed == i) {
			if (i == PA_POWEROFF) {
				fr = 0.93f; fg = 0.30f; fb = 0.34f;
			} else {
				fr = 0.76f; fg = 0.70f; fb = 1.0f;
			}
			ir = ig = ib = 1.0f;
		} else if (i == PA_POWEROFF) {
			fr = 0.30f; fg = 0.10f; fb = 0.13f;
			ir = 0.95f; ig = 0.35f; ib = 0.38f;
		} else {
			fr = 0.28f; fg = 0.25f; fb = 0.40f;
			ir = 0.95f; ig = 0.93f; ib = 1.0f;
		}
		circle(cx, cy, 25, fr, fg, fb, 0.96f);
		if (i == PA_LOCK) {
			arc_stroke(cx, cy - 4, 6, M_PI, 2 * M_PI, 2.0f,
				   ir, ig, ib, 0.95f);
			solid_round(cx - 7, cy - 4, 14, 11, 2.5f,
				    ir, ig, ib, 0.95f);
		} else if (i == PA_RESTART_DENIAL) {
			qc_icon(QI_ROT, cx, cy, 17, ir, ig, ib, 0.95f);
		} else {
			qc_icon(QI_POWER, cx, cy, 17, ir, ig, ib, 0.95f);
		}
		text_draw(&f_ui, 7, cx, 255, labels[i],
			  1, 1, 1, 0.92f, 1, 0);
	}
	if (power_armed >= 0 && notes[power_armed]) {
		float nw = text_width(&f_ui, 8, notes[power_armed]);

		text_draw(&f_ui, 8, (W - nw) / 2, 282,
			  notes[power_armed], 0.95f, 0.93f, 1.0f,
			  0.92f, 0, 0);
	}
	text_layer_end();
}

static void read_file_line(const char *path, char *buf, size_t n)
{
	FILE *f = fopen(path, "r");

	buf[0] = 0;
	if (!f)
		return;
	if (fgets(buf, (int)n, f)) {
		char *e = buf + strlen(buf);

		while (e > buf && (e[-1] == '\n' || e[-1] == '\r'))
			*--e = 0;
	}
	fclose(f);
}

static void sysinfo_row(float x, float *y, const char *key, const char *value)
{
	text_draw(&f_ui, 8, x, *y, key, 0.60f, 0.62f, 0.72f, 0.95f, 0, 0);
	text_draw(&f_ui, 8, x + 62, *y, value, 1, 1, 1, 0.95f, 0, 0);
	*y += 25;
}

/* Compact System sheet for the control-centre gear button. Settings and
 * Welcome are a separate GPUI application outside Denial's repository, so
 * this shows the real device facts those screens would summarize. */
static void info_layer(void)
{
	char model[64] = "Motorola Backflip", kernel[96], mem[96] = "";
	char bat[64], up[64] = "", line[64];
	long mem_total = 0, mem_avail = 0;
	FILE *f;
	float y;

	read_file_line("/proc/device-tree/model", model, sizeof(model));
	if (!model[0])
		snprintf(model, sizeof(model), "Motorola Backflip");
	read_file_line("/proc/version", kernel, sizeof(kernel));
	kernel[42] = 0;
	f = fopen("/proc/meminfo", "r");
	if (f) {
		while (fgets(line, sizeof(line), f)) {
			long kb;

			if (sscanf(line, "MemTotal: %ld kB", &kb) == 1)
				mem_total = kb;
			else if (sscanf(line, "MemAvailable: %ld kB", &kb) == 1)
				mem_avail = kb;
		}
		fclose(f);
	}
	snprintf(mem, sizeof(mem), "%ld MB free / %ld MB",
		 mem_avail / 1024, mem_total / 1024);
	snprintf(bat, sizeof(bat), "%d%% %s", bat_cache,
		 bat_charging ? "Charging" : "Discharging");
	f = fopen("/proc/uptime", "r");
	if (f) {
		double sec = 0;

		if (fscanf(f, "%lf", &sec) == 1)
			snprintf(up, sizeof(up), "%dh %02dm",
				 (int)(sec / 3600), (int)(sec / 60) % 60);
		fclose(f);
	}

	glDisable(GL_DEPTH_TEST);
	glEnable(GL_BLEND);
	glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
	text_layer_begin();
	text_alpha = 1;
	solid_round(-10, -10, W + 20, H + 20, 0,
		    0.01f, 0.01f, 0.03f, 0.52f);
	glass_bg_tex = 0;
	glass_panel(18, 112, 284, 258, 18, 4, 2.5f, 0.60f, 0.18f);
	solid_round(19, 113, 282, 256, 17,
		    0.07f, 0.06f, 0.11f, 0.84f);
	text_draw(&f_ui, 16, 34, 148, "System", 1, 1, 1, 0.96f, 0, 1);
	y = 182;
	sysinfo_row(34, &y, "Device", model);
	sysinfo_row(34, &y, "Kernel", kernel);
	sysinfo_row(34, &y, "Memory", mem);
	sysinfo_row(34, &y, "Battery", bat);
	sysinfo_row(34, &y, "Uptime", up);
	text_draw(&f_ui, 8, W / 2, 346, "Tap anywhere to close",
		  1, 1, 1, 0.70f, 1, 0);
	text_layer_end();
}

/* A130_SNAP=<path> writes a PPM of the current frame (debugging) */
static void snap_write(const char *path)
{
	static unsigned short px[W * H];
	static unsigned char row[W * 3];
	FILE *f = fopen(path, "wb");

	if (!f)
		return;
	glFinish();
	glPixelStorei(GL_PACK_ALIGNMENT, 2);
	glReadPixels(0, 0, W, H, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, px);
	fprintf(f, "P6\n%d %d\n255\n", W, H);
	for (int y = H - 1; y >= 0; y--) {
		for (int x = 0; x < W; x++) {
			unsigned v = px[y * W + x];

			row[x * 3 + 0] = ((v >> 11) & 31) * 255 / 31;
			row[x * 3 + 1] = ((v >> 5) & 63) * 255 / 63;
			row[x * 3 + 2] = (v & 31) * 255 / 31;
		}
		fwrite(row, 1, sizeof(row), f);
	}
	fclose(f);
	if (getenv("A130_TDBG"))
		fprintf(stderr, "snap: %s\n", path);
}

static int frame(void)
{
	char hm[16], date[64];
	int bat = bat_cache;
	float p = panel_p;

	clock_strings(hm, sizeof(hm), date, sizeof(date));

	glClearColor(0.02f, 0.01f, 0.04f, 1);
	glClear(GL_COLOR_BUFFER_BIT);
	glDisable(GL_DEPTH_TEST);
	glEnable(GL_BLEND);
	glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
	glass_bg_tex = 0;
	text_y_offset = 0;
	if (getenv("A130_TDBG")) {
		static int nf;

		if (nf++ < 3)
			fprintf(stderr, "frame p=%.2f batch=%d ready=%d\n",
				p, batching, panel_blur_ready);
	}
	if (locked) {
		lock_layer(hm, date, bat);
		egl_a130_set_rect(0, 0, 0, 0);
		glDisable(GL_BLEND);
		return 0;
	}
	if (power_menu_open) {
		home_layer(1, hm, date, bat);
		power_menu_draw();
		egl_a130_set_rect(0, 0, 0, 0);
		glDisable(GL_BLEND);
		return 0;
	}
	if (info_open) {
		home_layer(1, hm, date, bat);
		info_layer();
		egl_a130_set_rect(0, 0, 0, 0);
		glDisable(GL_BLEND);
		return 0;
	}
	if (drawer_p > 0.001f) {
		/* The app drawer is a full-screen glass sheet over a frozen
		 * home, with apps sorted by name (HomeAppDrawer). */
		if (!panel_blur_ready || panel_blur_dirty) {
			home_layer(0, hm, date, bat);
			panel_blur_capture();
			panel_blur_upload();
			panel_blur_dirty = 0;
		}
		home_layer(1, hm, date, bat);
		glass_bg_tex = blurtex;
		glass_bg_scale = TEX;
		text_layer_begin();
		text_alpha = 1;
		panel_background(drawer_p);
		text_layer_end();
		glass_bg_tex = blurtex;
		glass_bg_scale = TEX;
		text_layer_begin();
		batch_begin(blurtex ? blurtex : wallpaper_blur);
		drawer_draw(drawer_p);
		batch_flush();
		text_layer_end();
		glass_bg_tex = 0;
		glass_bg_scale = TEX;
	} else {
		/* the panel background fades in over the first third of the
		 * slide and is opaque after that, so the home layer below it
		 * is only worth drawing while it still shows through */
		float bg_a = p * 3.0f;
		int draw_home;

		if (bg_a > 1.0f)
			bg_a = 1.0f;
		draw_home = (bg_a < 0.999f) || !panel_blur_ready;

		if (draw_home)
			home_layer(p <= 0.001f, hm, date, bat);

		if (p > 0.001f) {
			if (draw_home &&
			    (!panel_blur_ready || panel_blur_dirty)) {
				panel_blur_capture();
				panel_blur_upload();
				panel_blur_dirty = 0;
			}
			glass_bg_tex = blurtex;
			glass_bg_scale = TEX;
			text_layer_begin();
			panel_background(bg_a);
			batch_begin(blurtex);
			if (panel_mode == 1)
				notif_draw(p);
			else if (panel_mode == 2)
				qc_draw(p);
			status_bar_draw();
			gliding_clock_draw(p, hm, date);
			batch_flush();
			text_layer_end();
			glass_bg_tex = 0;
			glass_bg_scale = TEX;
		}
	}

	solid_round(128, 468, 64, 4, 2, 1, 1, 1, 0.80f);
	egl_a130_set_rect(0, 0, 0, 0);
	glDisable(GL_BLEND);
	return 0;
}

/* only the volume pill (and the percentage beside it): the rest of the
 * home screen stays on fb0 from the last full frame. */
static int frame_partial(void)
{
	const float sx = 266, sy = 138, sw = 54, sh = 212;

	glDisable(GL_DEPTH_TEST);
	glEnable(GL_BLEND);
	glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
	glEnable(GL_SCISSOR_TEST);
	glScissor((GLint)sx, (GLint)(H - (sy + sh)), (GLsizei)sw, (GLsizei)sh);

	wallpaper_region(sx, sy, sw, sh);
	solid_round(180, 300, 200, 280, 46, 0.20f, 0.28f, 0.48f, 0.05f);
	if (napps > 4)
		app_tile_dyn(252, 342, 40, &apps[4]);
	if (vol_hud_a > 0.001f)
		slider_draw();

	glDisable(GL_SCISSOR_TEST);
	glDisable(GL_BLEND);
	egl_a130_set_rect((int)sx, (int)sy, (int)sw, (int)sh);
	return 0;
}

/* one control-centre tile changed (slider drag): repaint just that box */
static int frame_panel_part(int i)
{
	QcTile *t = &qc[i];
	int x0 = (int)(t->x - 4), y0 = (int)(t->y - 4);
	int x1 = (int)(t->x + t->w + 4), y1 = (int)(t->y + t->h + 4);

	if (x0 < 0) x0 = 0;
	if (y0 < 0) y0 = 0;
	if (x1 > W) x1 = W;
	if (y1 > H) y1 = H;
	if (x1 <= x0 || y1 <= y0)
		return 0;

	glDisable(GL_DEPTH_TEST);
	glEnable(GL_BLEND);
	glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
	glEnable(GL_SCISSOR_TEST);
	glScissor(x0, H - y1, x1 - x0, y1 - y0);

	glass_bg_tex = blurtex;
	glass_bg_scale = TEX;
	panel_region(x0, y0, x1 - x0, y1 - y0);

	text_layer_begin();
	text_alpha = 1.0f;
	batch_begin(blurtex);
	qc_tile_draw(t, 1.0f, 0.0f);
	batch_flush();
	text_layer_end();

	glDisable(GL_SCISSOR_TEST);
	glDisable(GL_BLEND);
	glass_bg_tex = 0;
	glass_bg_scale = TEX;
	egl_a130_set_rect(x0, y0, x1 - x0, y1 - y0);
	return 0;
}

/* fbcon keeps drawing to /dev/fb0 (cursor, getty output).  Once the home
 * screen owns the panel, unbind it so partial presents stay clean. */

/* the display must not go black under the UI: undo any fb blanking */
static void display_keep_awake(void)
{
	if (blank_fd < 0 && !getenv("A130_HOST"))
		blank_fd = open("/sys/class/graphics/fb0/blank", O_RDWR);
	if (blank_fd < 0)
		return;
	if (lseek(blank_fd, 0, SEEK_SET) >= 0) {
		char b = 0;

		if (read(blank_fd, &b, 1) == 1 && b != '0') {
			lseek(blank_fd, 0, SEEK_SET);
			if (write(blank_fd, "0", 1) < 0) { /* keep going */ }
		}
	}
}

static void console_release(void)
{
	glob_t g;

	/* tell the VT not to paint over the app; this is the fbdev
	 * equivalent of taking the display */
	console_fd = open("/dev/tty0", O_RDWR);
	if (console_fd >= 0) {
		if (ioctl(console_fd, KDSETMODE, KD_GRAPHICS) < 0 &&
		    getenv("A130_TDBG"))
			perror("glasshome: KDSETMODE");
	}
	if (glob("/sys/class/vtconsole/vtcon*", 0, NULL, &g) != 0)
		return;
	for (size_t i = 0; i < g.gl_pathc; i++) {
		char path[320], name[128];
		FILE *f;

		snprintf(path, sizeof(path), "%s/name", g.gl_pathv[i]);
		f = fopen(path, "r");
		if (!f)
			continue;
		if (!fgets(name, sizeof(name), f)) {
			fclose(f);
			continue;
		}
		fclose(f);
		if (!strstr(name, "frame buffer"))
			continue;
		snprintf(path, sizeof(path), "%s/bind", g.gl_pathv[i]);
		f = fopen(path, "r");
		if (f) {
			int b = fgetc(f);

			fclose(f);
			if (b == '0')
				continue;
		}
		f = fopen(path, "w");
		if (!f)
			continue;
		fputs("0", f);
		fclose(f);
		if (getenv("A130_TDBG"))
			fprintf(stderr, "released console %s\n", g.gl_pathv[i]);
	}
	globfree(&g);
}

int main(int argc, char **argv)
{
	const char *dir = argc > 1 ? argv[1] : ".";
	char path[512];

	snprintf(self_dir_path, sizeof(self_dir_path), "%s", dir);
	EGLDisplay dpy;
	EGLConfig cfg;
	EGLint major, minor, n;
	EGLSurface surf;
	EGLContext ctx;
	EGLint sw, sh;

	snprintf(path, sizeof(path), "%s/fonts/DejaVuSans-ExtraLight.ttf", dir);
	if (font_load(&f_light, path))
		return 1;
	snprintf(path, sizeof(path), "%s/fonts/DejaVuSans.ttf", dir);
	if (font_load(&f_ui, path))
		return 1;
	snprintf(path, sizeof(path), "%s/fonts/DejaVuSansMono.ttf", dir);
	if (font_load(&f_mono, path))
		return 1;

	dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
	if (!eglInitialize(dpy, &major, &minor)) {
		fprintf(stderr, "glasshome: eglInitialize failed\n");
		return 1;
	}
	{
		static const EGLint ca[] = {
			EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
			EGL_DEPTH_SIZE, 0,
			EGL_RENDERABLE_TYPE, EGL_OPENGL_ES_BIT,
			EGL_NONE
		};

		if (!eglChooseConfig(dpy, ca, &cfg, 1, &n) || !n) {
			fprintf(stderr, "glasshome: no EGL config\n");
			return 1;
		}
	}
	surf = eglCreateWindowSurface(dpy, cfg, 0, NULL);
	ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, NULL);
	if (surf == EGL_NO_SURFACE || ctx == EGL_NO_CONTEXT ||
	    !eglMakeCurrent(dpy, surf, surf, ctx)) {
		fprintf(stderr, "glasshome: EGL setup failed 0x%x\n", eglGetError());
		return 1;
	}
	eglQuerySurface(dpy, surf, EGL_WIDTH, &sw);
	eglQuerySurface(dpy, surf, EGL_HEIGHT, &sh);
	printf("glasshome: EGL %d.%d %dx%d\n", major, minor, sw, sh);

	glViewport(0, 0, sw, sh);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glOrtho(0, W, H, 0, -1, 1);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();

	no_text = getenv("A130_NOTEXT") != NULL;
	if (!getenv("A130_HOST")) {
		console_release();
		display_keep_awake();
		if (getenv("A130_TDBG"))
			fprintf(stderr, "init: console released\n");
	}
	wallpaper_build(dir);
	if (getenv("A130_TDBG"))
		fprintf(stderr, "init: wallpaper\n");
	text_layer_init();
	pct_init();
	if (getenv("A130_TDBG"))
		fprintf(stderr, "init: text/pct\n");
	napps = scan_apps(dir, apps, DENIAL_MAX_APPS);
	if (getenv("A130_TDBG"))
		fprintf(stderr, "init: apps %d\n", napps);
	printf("glasshome: %d desktop apps\n", napps);
	notif_seed_demo();
	if (!getenv("A130_HOST")) {
		alsa_init();
		input_init();
		bright_init();
		bat_cache = battery_level();
		bat_charging = battery_charging();
	} else {
		bat_cache = 65;
	}
	qc_init_states();
	low_battery_update(bat_cache, bat_charging);
	{
		const char *hp = getenv("HOST_PANEL");

		if (hp && !strcmp(hp, "notif")) {
			panel_mode = 1;
			panel_p = 1;
			panel_open = 1;
		} else if (hp && !strcmp(hp, "qc")) {
			panel_mode = 2;
			panel_p = 1;
			panel_open = 1;
		} else if (hp && !strcmp(hp, "drawer")) {
			drawer_open = 1;
			drawer_p = 1;
		} else if (hp && !strcmp(hp, "power")) {
			power_menu_open = 1;
		} else if (hp && !strcmp(hp, "info")) {
			info_open = 1;
		}
		if (getenv("A130_LOCK"))
			locked = 1;
		{
			const char *ps = getenv("PANEL_SLIDER");

			if (ps)
				panel_slider = atoi(ps);
		}
		if (getenv("HOST_VOLHUD")) {
			vol_hud_a = 1;
			vol_hud_until = now_s() + 3600;
		}
		if (getenv("HOST_WAVE"))
			sscanf(getenv("HOST_WAVE"), "%f,%f",
			       &wave_amp, &wave_dir);
		if (getenv("HOST_WAVEB"))
			sscanf(getenv("HOST_WAVEB"), "%f,%f",
			       &bright_amp, &bright_dir);
	}
	{
		double last = now_s(), battime = last, demo_t = last, fps_t = last;
		int demo = getenv("A130_DEMO") != NULL;
		int show_fps = getenv("A130_FPS") != NULL;
		int fast = getenv("A130_SLOW") == NULL;
		char last_hm[16] = "", last_date[64] = "";
		int last_bat = -1, started = 0;
		int fps_n = 0;

		for (int i = 0; i < NQC; i++) {
			qc[i].fill = qc[i].on ? 1.0f : 0.0f;
			qc[i].centre = 0.5f;
		}
		bright_prev = bright_pct;
		last_alsa = -1;
		alsa_set((int)vol);
		last_alsa = (int)vol;
		for (;;) {
			double now = now_s();
			float dt = now - last;

			last = now;
			if (dt > 0.2f)
				dt = 0.2f;
			input_poll();
			{
				static int sf;
				const char *sw = getenv("A130_SWIPE");

				swing_frame++;
				if (sw) {
					int sx = sw[0] == 'q' ? 240 : 80;
					int closing = strstr(sw, "close") != NULL;

					sf++;
					if (sf == 3)
						panel_touch_down(sx, 40);
					else if (sf > 3 && sf <= 23)
						panel_touch_move(sx, 40 +
								 (sf - 3) * 12);
					else if (sf == 24)
						panel_touch_up();
					else if (closing && sf == 35)
						panel_touch_down(80, 400);
					else if (closing && sf > 35 && sf <= 55)
						panel_touch_move(80, 400 -
								 (sf - 35) * 12);
					else if (closing && sf == 56)
						panel_touch_up();
					else if (getenv("A130_TAP") && sf == 36) {
						int tx = 88, ty = 112;

						sscanf(getenv("A130_TAP"), "%d,%d",
						       &tx, &ty);
						fprintf(stderr,
							"tap %d,%d p=%.2f mode=%d\n",
							tx, ty, panel_p,
							panel_mode);
						panel_touch_down(tx, ty);
						fprintf(stderr, "  bright=%.1f\n",
							bright_pct);
						panel_touch_up();
					}
				}
			}
			if (demo && now - demo_t > 2.5) {
				vol_target_set(vol_target > 50 ? 20 : 80);
				demo_t = now;
			}
			vol_update(dt);
			{
				float bv = (bright_pct - bright_prev) /
					   (dt > 0.001f ? dt : 0.001f);

				bright_prev = bright_pct;
				liquid_anim(&bright_amp, &bright_dir, bv, dt);
			}
			{
				float want = now_s() < vol_hud_until ? 1.0f : 0.0f;

				vol_hud_a += (want - vol_hud_a) *
					     fminf(1.0f, dt * 9.0f);
				if (vol_hud_a < 0.004f)
					vol_hud_a = 0;
			}
			panel_update(dt);
			if (now - battime > 2)
				display_keep_awake();
			if (now - battime > 5) {
				bat_cache = battery_level();
				bat_charging = battery_charging();
				battime = now;
				if (low_battery_update(bat_cache, bat_charging))
					force_full = 1;
				if (panel_mode == 2)
					panel_dirty_tile = NQC - 1;
			}
			{
				char hm[16], date[64];
				int full;

				clock_strings(hm, sizeof(hm), date, sizeof(date));
				{
					/* the shade was on screen last frame and is
					 * gone now: repaint the home in full once,
					 * or its half-faded borders stay behind */
					int drawn = panel_p > 0.001f ||
						    panel_drag || panel_pending;

					if (panel_was_drawn && !drawn)
						force_full = 1;
					panel_was_drawn = drawn;
				}
				full = !fast || !started || force_full ||
				       qc_anim ||
				       panel_p > 0.001f || panel_drag || panel_pending ||
				       locked || power_menu_open || info_open ||
				       drawer_p > 0.001f || drawer_drag ||
				       home_swipe ||
				       fabsf(home_page_p - home_page_target) > 0.0005f ||
				       strcmp(hm, last_hm) || strcmp(date, last_date) ||
				       bat_cache != last_bat;
				if (getenv("A130_TDBG")) {
					static int dbgf = -1;
					if (full != dbgf) {
						fprintf(stderr, "frame full=%d\n", full);
						dbgf = full;
					}
				}
				if (panel_p >= 0.999f && !panel_drag &&
				    !locked && !power_menu_open && !info_open &&
				    drawer_p <= 0.001f &&
				    (panel_slider >= 0 ||
				     panel_dirty_tile >= 0)) {
					frame_panel_part(panel_slider >= 0 ?
							 panel_slider :
							 panel_dirty_tile);
					panel_dirty_tile = -1;
					snprintf(last_hm, sizeof(last_hm), "%s", hm);
					snprintf(last_date, sizeof(last_date), "%s", date);
					last_bat = bat_cache;
					started = 1;
					eglSwapBuffers(dpy, surf);
					fps_n++;
					usleep(fast ? 2000 : 15000);
					continue;
				}
				if (full && !force_full && !fps_dirty &&
				    !qc_anim && !getenv("A130_NOIDLE") &&
				    (panel_p <= 0.001f || panel_p >= 0.999f) &&
				    !panel_drag && !panel_pending &&
				    !drawer_drag && !home_swipe &&
				    fabsf(drawer_p -
					  (drawer_open ? 1.0f : 0.0f)) < 0.001f &&
				    fabsf(home_page_p -
					  home_page_target) < 0.001f &&
				    notif_drag_index < 0 &&
				    panel_dirty_tile < 0 &&
				    !strcmp(hm, last_hm) &&
				    !strcmp(date, last_date) &&
				    bat_cache == last_bat &&
				    vol == vol_target && wave_amp == 0.0f &&
				    slider_def == 0.0f &&
				    (!locked || vol_hud_a == 0.0f)) {
					/* nothing on screen moves */
					usleep(fast ? 2000 : 15000);
					continue;
				}
				if (panel_p <= 0.001f && panel_blur_dirty &&
				    vol == vol_target && wave_amp == 0.0f &&
				    vol_hud_a == 0.0f) {
					/* draw the home without its chrome, grab
					 * that as the panel blur, then repaint */
					home_layer(0, hm, date, bat_cache);
					panel_blur_capture();
					panel_blur_upload();
					panel_blur_dirty = 0;
					force_full = 1;
					full = 1;
				}
				if (full) {
					force_full = 0;
					snprintf(last_hm, sizeof(last_hm), "%s", hm);
					snprintf(last_date, sizeof(last_date), "%s", date);
					last_bat = bat_cache;
					started = 1;
					frame();
					{
						const char *snap = getenv("A130_SNAP");
						static int snap_done;

						if (snap && !snap_done) {
							const char *sf2 =
								getenv("A130_SNAP_FRAME");
							int at = sf2 ? atoi(sf2) : 40;

							if (swing_frame >= at) {
								snap_write(snap);
								snap_done = 1;
							}
						}
					}
				} else {
					frame_partial();
				}
			}
			eglSwapBuffers(dpy, surf);
			fps_n++;
			if (show_fps && now - fps_t >= 1.0) {
				fprintf(stderr, "fps %d\n", fps_n);
				fps_n = 0;
				fps_t = now;
			}
			usleep(fast ? 2000 : 15000);
		}
	}
	return 0;
}
