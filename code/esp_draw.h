/* SPDX-License-Identifier: GPL-2.0 */
/*
 * esp_draw.h - ESP 绘制与投影（纯内存运算，内核与主机测试共用）
 *
 * 坐标系说明：游戏是横屏，画布按横屏开（GW x GH），最后由 esp.c 按
 * drm.c 里同样的旋转方式写进 dumb buffer，所以这里只用横屏坐标。
 */
#ifndef _ESP_DRAW_H
#define _ESP_DRAW_H

#ifdef __KERNEL__
#include <linux/types.h>
#include <linux/string.h>
#include "ascii.h"
typedef u32 ed_u32;
typedef s32 ed_s32;
#else
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "ascii.h"
typedef uint32_t ed_u32;
typedef int32_t  ed_s32;
#endif

#define ED_MAX_ENTS 64
#define ED_BONES    10

/* 颜色：0xAARRGGBB，和 DRM_FORMAT_ARGB8888 一致 */
#define ED_RGBA(r, g, b, a) \
	(((ed_u32)(a) << 24) | ((ed_u32)(r) << 16) | ((ed_u32)(g) << 8) | (ed_u32)(b))

struct ed_v3 { float x, y, z; };

struct ed_cam {
	struct ed_v3 pos;
	float yaw, pitch, fov;   /* 弧度 / 弧度 / 角度 */
	ed_s32 w, h;             /* 横屏画布宽高 */
};

struct ed_box {
	float x, y, w, h;        /* 左上角 + 尺寸 */
	int   on;
	float dist;              /* 米 */
};

struct ed_ent {
	int      valid;
	int      team;
	int      is_bot;
	float    hp, max_hp;
	char     name[16];
	char     weapon[16];
	struct ed_v3 feet;
	struct ed_v3 head;
	struct ed_v3 bone[ED_BONES];   /* 头 颈 胸 腰 左手 右手 左膝 右膝 左足 右足 */
	ed_u32   bone_ok;
};

struct ed_canvas {
	ed_u32 *px;
	ed_s32  w, h, stride;
	/* 脏区：本帧实际写过像素的包围盒，blit 只搬这块，省 CPU */
	ed_s32  dx0, dy0, dx1, dy1;
};

/* ---------------- 基础 ---------------- */

static inline float ed_sinf(float x)
{
	const float TWO_PI = 6.2831853f;
	const float PI = 3.1415927f;
	float x2, y;

	x = x - TWO_PI * (float)(int)(x / TWO_PI);
	if (x > PI) x -= TWO_PI;
	if (x < -PI) x += TWO_PI;
	if (x > 1.5707963f) x = PI - x;
	if (x < -1.5707963f) x = -PI - x;
	x2 = x * x;
	y = 1.0f - x2 / 6.0f + x2 * x2 / 120.0f - x2 * x2 * x2 / 5040.0f +
	    x2 * x2 * x2 * x2 / 362880.0f;
	return x * y;
}

static inline float ed_cosf(float x)
{
	return ed_sinf(x + 1.5707963f);
}

static inline float ed_tanf(float x)
{
	float c = ed_cosf(x);

	if (c > -0.0001f && c < 0.0001f)
		c = 0.0001f;
	return ed_sinf(x) / c;
}

static inline void ed_clear(struct ed_canvas *c)
{
	if (!c->px)
		return;
	memset(c->px, 0, (size_t)c->stride * c->h * sizeof(ed_u32));
	c->dx0 = c->w;
	c->dy0 = c->h;
	c->dx1 = -1;
	c->dy1 = -1;
}

/* 本次绘制是否落过像素 */
static inline int ed_dirty(struct ed_canvas *c)
{
	return c->dx1 >= c->dx0 && c->dy1 >= c->dy0;
}

static inline void ed_blend(struct ed_canvas *c, int x, int y, ed_u32 col)
{
	ed_u32 a, d, sr, sg, sb, dr, dg, db;
	ed_u32 *p;

	if ((unsigned)x >= (unsigned)c->w || (unsigned)y >= (unsigned)c->h)
		return;
	a = col >> 24;
	if (!a)
		return;
	p = c->px + (size_t)y * c->stride + x;
	if (x < c->dx0) c->dx0 = x;
	if (y < c->dy0) c->dy0 = y;
	if (x > c->dx1) c->dx1 = x;
	if (y > c->dy1) c->dy1 = y;
	if (a == 255) {
		*p = col;
		return;
	}
	d = *p;
	sr = (col >> 16) & 255;
	sg = (col >> 8) & 255;
	sb = col & 255;
	dr = (d >> 16) & 255;
	dg = (d >> 8) & 255;
	db = d & 255;
	sr = (sr * a + dr * (255 - a)) / 255;
	sg = (sg * a + dg * (255 - a)) / 255;
	sb = (sb * a + db * (255 - a)) / 255;
	*p = 0xFF000000 | (sr << 16) | (sg << 8) | sb;
}

static inline void ed_fill(struct ed_canvas *c, int x0, int y0, int x1, int y1, ed_u32 col)
{
	int x, y;

	if (x0 > x1) { int t = x0; x0 = x1; x1 = t; }
	if (y0 > y1) { int t = y0; y0 = y1; y1 = t; }
	if (x1 < 0 || y1 < 0 || x0 >= c->w || y0 >= c->h)
		return;
	for (y = y0; y <= y1; y++)
		for (x = x0; x <= x1; x++)
			ed_blend(c, x, y, col);
}

static inline void ed_line(struct ed_canvas *c, int x0, int y0, int x1, int y1, int t, ed_u32 col)
{
	int dx = x1 - x0, dy = y1 - y0;
	int steps = (dx > 0 ? dx : -dx);
	int sy = (dy > 0 ? dy : -dy);
	int i, k;

	if (sy > steps)
		steps = sy;
	if (!steps)
		return;
	for (i = 0; i <= steps; i++) {
		int x = x0 + dx * i / steps;
		int y = y0 + dy * i / steps;

		for (k = -t / 2; k <= t / 2; k++) {
			ed_blend(c, x + k, y, col);
			ed_blend(c, x, y + k, col);
		}
	}
}

/* 16x32 ASCII，复用 ui.c 用的同一份 aa_tab 4bit alpha 字模 */
static inline const struct aa_glyph *ed_glyph(unsigned char ch)
{
	int i;

	for (i = 0; i < (int)(sizeof(aa_tab) / sizeof(aa_tab[0])); i++)
		if (aa_tab[i].ch == ch)
			return &aa_tab[i];
	return NULL;
}

static inline void ed_text(struct ed_canvas *c, int x, int y, const char *s, ed_u32 col)
{
	const unsigned char *p = (const unsigned char *)s;

	while (p && *p) {
		const struct aa_glyph *g = ed_glyph(*p);
		int gx, gy;

		if (g) {
			for (gy = 0; gy < 32; gy++) {
				for (gx = 0; gx < 16; gx++) {
					unsigned int al = g->a[gy][gx >> 1];
					ed_u32 base = col & 0xFFFFFF;

					al = (gx & 1) ? (al & 15) : (al >> 4);
					if (!al)
						continue;
					ed_blend(c, x + gx, y + gy,
						 base | ((al * 17) << 24));
				}
			}
		}
		x += 16;
		p++;
	}
}

static inline int ed_text_w(const char *s)
{
	return s ? (int)strlen(s) * 16 : 0;
}

/* ---------------- 投影 ---------------- */

static inline int ed_project(const struct ed_cam *cam, struct ed_v3 w, float *sx,
			     float *sy, float *depth)
{
	float cy = ed_cosf(cam->yaw), syaw = ed_sinf(cam->yaw);
	float cp = ed_cosf(cam->pitch), sp = ed_sinf(cam->pitch);
	struct ed_v3 fwd = { cp * cy, cp * syaw, sp };
	struct ed_v3 right = { -syaw, cy, 0.0f };
	struct ed_v3 up = { -sp * cy, -sp * syaw, cp };
	struct ed_v3 d;
	float x, y, z, f, fov;

	d.x = w.x - cam->pos.x;
	d.y = w.y - cam->pos.y;
	d.z = w.z - cam->pos.z;
	x = d.x * right.x + d.y * right.y + d.z * right.z;
	y = d.x * up.x + d.y * up.y + d.z * up.z;
	z = d.x * fwd.x + d.y * fwd.y + d.z * fwd.z;
	if (depth)
		*depth = z;
	if (z < 0.05f)
		return 0;
	fov = cam->fov > 1.0f ? cam->fov : 90.0f;
	f = ((float)cam->h * 0.5f) / ed_tanf(fov * 0.5f * 0.0174532925f);
	*sx = (float)cam->w * 0.5f + (x / z) * f;
	*sy = (float)cam->h * 0.5f - (y / z) * f;
	return 1;
}

/* 世界实体 -> 屏幕包围盒；返回 0 表示视锥外或过近 */
static inline int ed_box_of(const struct ed_cam *cam, const struct ed_ent *e, struct ed_box *out)
{
	float fx, fy, hx, hy, fd, hd;
	struct ed_v3 head = e->head;

	if (head.z <= e->feet.z)
		head.z = e->feet.z + 1.8f;
	if (!ed_project(cam, e->feet, &fx, &fy, &fd))
		return 0;
	if (!ed_project(cam, head, &hx, &hy, &hd))
		return 0;
	if (fd <= 20.0f)
		return 0;
	if (fx < -400.0f || fy < -400.0f ||
	    fx > (float)cam->w + 400.0f || fy > (float)cam->h + 400.0f)
		return 0;

	out->h = fy - hy;
	if (out->h < 6.0f)
		return 0;
	out->w = out->h * 0.52f;
	out->x = fx - out->w * 0.5f;
	out->y = hy;
	out->dist = fd * 0.01f;
	out->on = 1;
	return 1;
}

/* ---------------- 人物绘制 ---------------- */

struct ed_style {
	int box;
	int bones;
	int dist;
	int weapon;
	int team_color;
	ed_u32 enemy;
	ed_u32 mate;
};

static inline void ed_draw_corner_box(struct ed_canvas *c, const struct ed_box *b, ed_u32 col)
{
	float tw = b->w * 0.30f, th = b->h * 0.22f;
	int x0 = (int)b->x, y0 = (int)b->y;
	int x1 = (int)(b->x + b->w), y1 = (int)(b->y + b->h);
	ed_u32 thin = ((col >> 1) & 0x007F7F7F) | 0xFF000000;

	/* 细底框 */
	ed_line(c, x0, y0, x1, y0, 1, thin);
	ed_line(c, x0, y1, x1, y1, 1, thin);
	ed_line(c, x0, y0, x0, y1, 1, thin);
	ed_line(c, x1, y0, x1, y1, 1, thin);
	/* 四角加粗 */
	ed_line(c, x0, y0, x0 + (int)tw, y0, 3, col);
	ed_line(c, x0, y0, x0, y0 + (int)th, 3, col);
	ed_line(c, x1, y0, x1 - (int)tw, y0, 3, col);
	ed_line(c, x1, y0, x1, y0 + (int)th, 3, col);
	ed_line(c, x0, y1, x0 + (int)tw, y1, 3, col);
	ed_line(c, x0, y1, x0, y1 - (int)th, 3, col);
	ed_line(c, x1, y1, x1 - (int)tw, y1, 3, col);
	ed_line(c, x1, y1, x1, y1 - (int)th, 3, col);
}

static inline void ed_draw_health(struct ed_canvas *c, const struct ed_box *b, float hp, float maxhp)
{
	float ratio = maxhp > 1.0f ? hp / maxhp : 1.0f;
	int x = (int)b->x - 7;
	int top, len;

	if (ratio < 0.0f) ratio = 0.0f;
	if (ratio > 1.0f) ratio = 1.0f;
	ed_fill(c, x, (int)b->y, x + 4, (int)(b->y + b->h), ED_RGBA(0, 0, 0, 150));
	len = (int)(b->h * ratio);
	top = (int)(b->y + b->h) - len;
	ed_fill(c, x, top, x + 4, (int)(b->y + b->h),
		ED_RGBA(60, 230, 110, 235));
}

static inline void ed_draw_skeleton(struct ed_canvas *c, const struct ed_ent *e, ed_u32 col)
{
	/* 骨骼位序：头 颈 胸 腰 左手 右手 左膝 右膝 左足 右足 */
	static const int seg[][2] = {
		{ 0, 1 }, { 1, 2 }, { 2, 3 }, { 2, 4 }, { 2, 5 },
		{ 3, 6 }, { 3, 7 }, { 6, 8 }, { 7, 9 }
	};
	unsigned int i;

	for (i = 0; i < sizeof(seg) / sizeof(seg[0]); i++) {
		int a = seg[i][0], b = seg[i][1];

		if (!(e->bone_ok & (1u << a)) || !(e->bone_ok & (1u << b)))
			continue;
		ed_line(c, (int)e->bone[a].x, (int)e->bone[a].y,
			(int)e->bone[b].x, (int)e->bone[b].y, 2, col);
	}
}

static inline void ed_num1(char *dst, float v)
{
	int d10 = (int)(v * 10.0f + 0.5f);
	int ip = d10 / 10, fp = d10 % 10;
	int k = 0;

	if (ip > 999)
		ip = 999;
	if (ip >= 100)
		dst[k++] = (char)('0' + ip / 100);
	if (ip >= 10)
		dst[k++] = (char)('0' + (ip / 10) % 10);
	dst[k++] = (char)('0' + ip % 10);
	dst[k++] = '.';
	dst[k++] = (char)('0' + fp);
	dst[k] = 0;
}

static inline void ed_draw_ent(struct ed_canvas *c, const struct ed_cam *cam,
			       const struct ed_ent *e, const struct ed_style *st)
{
	struct ed_box b;
	ed_u32 col;
	char buf[24];

	if (!e->valid || !ed_box_of(cam, e, &b))
		return;
	if (b.dist > 900.0f)
		return;
	col = (st->team_color && e->team == 0) ? st->mate : st->enemy;

	if (st->box)
		ed_draw_corner_box(c, &b, col);
	ed_draw_health(c, &b, e->hp, e->max_hp);
	if (st->bones)
		ed_draw_skeleton(c, e, col);

	if (e->name[0])
		ed_text(c, (int)b.x, (int)b.y - 34, e->name, ED_RGBA(255, 255, 255, 235));
	if (st->dist) {
		ed_num1(buf, b.dist);
		{
			int n = (int)strlen(buf);

			buf[n] = 'M';
			buf[n + 1] = 0;
		}
		ed_text(c, (int)(b.x + b.w) + 8, (int)b.y, buf, ED_RGBA(255, 214, 92, 235));
	}
	if (st->weapon && e->weapon[0])
		ed_text(c, (int)b.x, (int)(b.y + b.h) + 4, e->weapon,
			ED_RGBA(180, 200, 255, 220));
}

#endif /* _ESP_DRAW_H */