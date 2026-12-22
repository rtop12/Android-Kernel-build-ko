// SPDX-License-Identifier: GPL-2.0
/*
 * ui.c - 界面绘制：绘图原语、字库排版、驱动页/绘制页渲染
 */

#include "disp_aux.h"
#include "cjk.h"
#include "ascii.h"
#include "avatar.h"

bool draw_flags[7];
int page;                       /* 当前选中的标签 */

/* ------------------------------------------------------------------ */
/* 绘图原语                                                            */
/* ------------------------------------------------------------------ */

static u32 mix(u32 a, u32 b, int num, int den)
{
	u32 r, g, bl;

	if (den <= 0)
		return a;
	r = (((a >> 16) & 255) * (den - num) + ((b >> 16) & 255) * num) / den;
	g = (((a >> 8) & 255) * (den - num) + ((b >> 8) & 255) * num) / den;
	bl = ((a & 255) * (den - num) + (b & 255) * num) / den;
	return (a & 0xFF000000) | (r << 16) | (g << 8) | bl;
}

static inline void put_px(u32 *b, int x, int y, u32 c)
{
	if ((unsigned)x < W && (unsigned)y < H)
		b[y * W + x] = c;
}

static bool in_rrect(int x, int y, int rx, int ry, int w, int h, int r)
{
	int dx, dy;

	if (x < rx || y < ry || x >= rx + w || y >= ry + h)
		return false;
	dx = x < rx + r ? rx + r - x - 1 : (x >= rx + w - r ? x - (rx + w - r) : -1);
	dy = y < ry + r ? ry + r - y - 1 : (y >= ry + h - r ? y - (ry + h - r) : -1);
	if (dx >= 0 && dy >= 0)
		return dx * dx + dy * dy <= r * r;
	return true;
}

static void fill_rrect(u32 *b, int rx, int ry, int w, int h, int r, u32 c)
{
	int x, y;

	for (y = ry; y < ry + h; y++)
		for (x = rx; x < rx + w; x++)
			if (in_rrect(x, y, rx, ry, w, h, r))
				put_px(b, x, y, c);
}

static void blend_px(u32 *b, int x, int y, u32 c)
{
	u32 a, d, sr, sg, sb, dr, dg, db;

	if ((unsigned)x >= W || (unsigned)y >= H)
		return;
	a = c >> 24;
	if (!a)
		return;
	if (a == 255) {
		b[y * W + x] = c;
		return;
	}
	d = b[y * W + x];
	sr = (c >> 16) & 255;
	sg = (c >> 8) & 255;
	sb = c & 255;
	dr = (d >> 16) & 255;
	dg = (d >> 8) & 255;
	db = d & 255;
	sr = (sr * a + dr * (255 - a)) / 255;
	sg = (sg * a + dg * (255 - a)) / 255;
	sb = (sb * a + db * (255 - a)) / 255;
	b[y * W + x] = 0xFF000000 | (sr << 16) | (sg << 8) | sb;
}

static void fill_rrect_a(u32 *b, int rx, int ry, int w, int h, int r, u32 c)
{
	int x, y;

	for (y = ry; y < ry + h; y++)
		for (x = rx; x < rx + w; x++)
			if (in_rrect(x, y, rx, ry, w, h, r))
				blend_px(b, x, y, c);
}

static void fill_rrect_grad(u32 *b, int rx, int ry, int w, int h, int r,
			    u32 top, u32 bot)
{
	int x, y;

	for (y = ry; y < ry + h; y++) {
		u32 c = mix(top, bot, y - ry, h - 1);

		for (x = rx; x < rx + w; x++)
			if (in_rrect(x, y, rx, ry, w, h, r))
				put_px(b, x, y, c);
	}
}

static void fill_circle(u32 *b, int cx, int cy, int r, u32 c)
{
	int x, y;

	for (y = cy - r; y <= cy + r; y++)
		for (x = cx - r; x <= cx + r; x++)
			if ((x - cx) * (x - cx) + (y - cy) * (y - cy) <= r * r)
				put_px(b, x, y, c);
}

static void draw_line(u32 *b, int x0, int y0, int x1, int y1, int t, u32 c)
{
	int dx = x1 - x0, dy = y1 - y0;
	int steps = max(abs(dx), abs(dy));
	int i, k;

	if (!steps)
		return;
	for (i = 0; i <= steps; i++) {
		int x = x0 + dx * i / steps;
		int y = y0 + dy * i / steps;

		for (k = -t / 2; k <= t / 2; k++)
			put_px(b, x + k, y, c);
		for (k = -t / 2; k <= t / 2; k++)
			put_px(b, x, y + k, c);
	}
}

static const struct cjk_glyph *find_cjk(unsigned int cp)
{
	int i;

	for (i = 0; i < (int)ARRAY_SIZE(cjk_tab); i++)
		if (cjk_tab[i].cp == cp)
			return &cjk_tab[i];
	return NULL;
}

static const struct aa_glyph *find_aa(unsigned char ch)
{
	int i;

	for (i = 0; i < (int)ARRAY_SIZE(aa_tab); i++)
		if (aa_tab[i].ch == ch)
			return &aa_tab[i];
	return NULL;
}

static void draw_str(u32 *b, int x, int y, const char *s, int sc, u32 c)
{
	const unsigned char *p = (const unsigned char *)s;

	while (*p) {
		unsigned int cp;
		int gx, gy, sx, sy;

		if (*p < 0x80) {
			const struct aa_glyph *g = find_aa(*p);

			if (g) {
				for (gy = 0; gy < 32; gy++) {
					for (gx = 0; gx < 16; gx++) {
						unsigned int al = g->a[gy][gx >> 1];

						al = (gx & 1) ? (al & 15) :
						     (al >> 4);
						if (!al)
							continue;
						al *= 17;
						for (sy = 0; sy < sc; sy++)
							for (sx = 0; sx < sc; sx++)
								blend_px(b,
									 x + gx * sc + sx,
									 y + gy * sc + sy,
									 (c & 0xFFFFFF) |
									 (al << 24));
					}
				}
			}
			p++;
			x += 16 * sc;
			continue;
		}
		if ((*p & 0xE0) == 0xC0) {
			cp = ((p[0] & 0x1F) << 6) | (p[1] & 0x3F);
			p += 2;
		} else if ((*p & 0xF0) == 0xE0) {
			cp = ((p[0] & 0x0F) << 12) | ((p[1] & 0x3F) << 6) |
			     (p[2] & 0x3F);
			p += 3;
		} else {
			p++;
			continue;
		}
		{
			const struct cjk_glyph *g = find_cjk(cp);

			if (g) {
				for (gy = 0; gy < 32; gy++) {
					for (gx = 0; gx < 32; gx++) {
						unsigned int al = g->a[gy][gx >> 1];

						al = (gx & 1) ? (al & 15) :
						     (al >> 4);
						if (!al)
							continue;
						al *= 17;
						for (sy = 0; sy < sc; sy++)
							for (sx = 0; sx < sc; sx++)
								blend_px(b,
									 x + gx * sc + sx,
									 y + gy * sc + sy,
									 (c & 0xFFFFFF) |
									 (al << 24));
					}
				}
			}
		}
		x += 32 * sc;
	}
}

/* 右对齐绘制（只用于 ASCII 十六进制串） */
static void draw_str_r(u32 *b, int right, int y, const char *s, u32 c)
{
	const unsigned char *p = (const unsigned char *)s;
	int w = 0;

	while (*p) {
		if (*p < 0x80) {
			w += 16;
			p++;
		} else {
			w += 32;
			p += (*p & 0xF0) == 0xE0 ? 3 : 2;
		}
	}
	draw_str(b, right - w, y, s, 1, c);
}

static void draw_avatar(u32 *b, int ox, int oy)
{
	int x, y;

	for (y = 0; y < AV_H; y++) {
		for (x = 0; x < AV_W; x++) {
			int i = y * AV_W + x;
			u32 al = (av_alpha[i >> 1] >> ((i & 1) * 4)) & 15;
			const unsigned char *pc;

			if (!al)
				continue;
			pc = av_pal[av_idx[i]];
			blend_px(b, ox + x, oy + y,
				 ((al * 17) << 24) |
				 (pc[0] << 16) | (pc[1] << 8) | pc[2]);
		}
	}
}

static void tab_icon(u32 *b, int idx, int cx, int cy, u32 c)
{
	int i;

	if (idx == 0) {
		for (i = 0; i < 4; i++) {
			int x = cx - 11 + (i & 1) * 13;
			int y = cy - 11 + (i >> 1) * 13;

			fill_rrect(b, x, y, 10, 10, 3, c);
		}
	} else if (idx == 1) {
		fill_rrect(b, cx - 11, cy - 9, 22, 4, 2, c);
		fill_rrect(b, cx - 11, cy - 2, 15, 4, 2, c);
		fill_rrect(b, cx - 11, cy + 5, 19, 4, 2, c);
	} else if (idx == 2) {
		fill_circle(b, cx, cy - 9, 3, c);
		fill_rrect(b, cx - 2, cy - 3, 4, 14, 2, c);
	} else {
		fill_rrect(b, cx - 11, cy - 10, 22, 4, 2, c);
		fill_rrect(b, cx - 11, cy - 2, 22, 4, 2, c);
		fill_rrect(b, cx - 11, cy + 6, 22, 4, 2, c);
		fill_circle(b, cx - 5, cy - 8, 4, c);
		fill_circle(b, cx + 4, cy, 4, c);
		fill_circle(b, cx - 2, cy + 8, 4, c);
	}
}

/* 格子三态：白=关闭，蓝=开启，灰=总按钮未开、不可点 */
enum { CELL_OFF, CELL_ON, CELL_DIS };

/* 长方格：只有功能名，状态用底色区分（蓝=开，白=关，灰=不可点） */
static void draw_cell(u32 *b, int x, int y, const char *name, int state)
{
	u32 name_fg;

	if (state == CELL_ON) {
		fill_rrect_grad(b, x, y, CELL_W, CELL_H, CELL_R,
				C_ACC1, C_ACC2);
		name_fg = 0xFFFFFFFF;
	} else if (state == CELL_OFF) {
		fill_rrect(b, x, y, CELL_W, CELL_H, CELL_R, 0xFFDDE3F0);
		fill_rrect(b, x + 2, y + 2, CELL_W - 4, CELL_H - 4,
			   CELL_R - 2, 0xFFFFFFFF);
		name_fg = C_DARK;
	} else {
		fill_rrect(b, x, y, CELL_W, CELL_H, CELL_R, 0xFFE2E5EE);
		fill_rrect(b, x + 2, y + 2, CELL_W - 4, CELL_H - 4,
			   CELL_R - 2, 0xFFEFF1F6);
		name_fg = 0xFFA7AFBF;
	}

	/* 功能名：左上角 */
	draw_str(b, x + 22, y + 11, name, 1, name_fg);
}

/* 行尾状态：圆点 + 已连接 / 未连接（均 3 字 = 96px） */
static void draw_status(u32 *b, int right, int cy, bool on)
{
	int x = right - 96;

	fill_circle(b, x - 26, cy, 8, on ? 0xFF12B76A : 0xFFB4BCCB);
	draw_str(b, x, cy - 16, on ? "已连接" : "未连接", 1,
		 on ? C_DARK : C_SUB);
}

void render(u32 *b)
{
	static const char *tabs[4] = { "驱动", "绘制", "瞄准", "物资" };
	int i, ty;

	/* 卡片底 */
	fill_rrect(b, 0, 0, W, H, RAD, C_EDGE);
	fill_rrect_grad(b, 2, 2, W - 4, H - 4, RAD - 2, C_TOP, C_BOT);

	/* 左侧栏 */
	fill_rrect(b, 2, 2, SIDE_W, H - 4, RAD - 2, C_SIDE);
	fill_rrect(b, SIDE_W - 30, 2, 30, H - 4, 0, C_SIDE);
	fill_rrect(b, SIDE_W, 2, 2, H - 4, 0, C_LINE);

	/* 品牌区：角色头像 + 名称 */
	draw_avatar(b, 60, 8);

	/* 四个功能标签 */
	for (i = 0; i < 4; i++) {
		bool sel = (page == i);
		u32 fg = sel ? 0xFFFFFFFF : C_SUB;

		ty = TAB_Y0 + i * TAB_STEP;
		if (sel) {
			fill_rrect_a(b, TAB_X, ty + 4, TAB_W, TAB_H, 24,
				     0x1A6C5CE7);
			fill_rrect_grad(b, TAB_X, ty, TAB_W, TAB_H, 24,
					C_ACC1, C_ACC2);
		}
		tab_icon(b, i, TAB_X + 32, ty + TAB_H / 2,
			 sel ? 0xFFFFFFFF : C_ICON_OFF);
		draw_str(b, TAB_X + 60, ty + (TAB_H - 32) / 2, tabs[i], 1, fg);
	}

	/* 驱动页内容：读内存状态 */
	if (page == 0) {
		int cx = 272, cw = 600, cy0 = 100, rh = 76, gap = 8;
		u32 border = 0xFFE7EAF4, fill = 0xFFFBFBFE;
		char vbuf[32];

		draw_str(b, cx, 44, "驱动", 1, C_DARK);
		{
			char eb[24];
			unsigned int n = esp_ent_count();

			if (n)
				snprintf(eb, sizeof(eb), "实体 %u", n);
			else
				strscpy(eb, "实体 --", sizeof(eb));
			draw_str_r(b, cx + cw, 44, eb,
				   n ? 0xFF12B76A : C_SUB);
		}

		/* 进程 */
		ty = cy0;
		fill_rrect(b, cx, ty, cw, rh, 20, border);
		fill_rrect(b, cx + 2, ty + 2, cw - 4, rh - 4, 18, fill);
		draw_str(b, cx + 24, ty + (rh - 32) / 2, "进程", 1, C_SUB);
		draw_str(b, cx + 132, ty + (rh - 32) / 2, TARGET_COMM, 1,
			 C_DARK);
		draw_status(b, cx + cw - 24, ty + rh / 2, mem_proc);

		/* 模块 */
		ty = cy0 + rh + gap;
		fill_rrect(b, cx, ty, cw, rh, 20, border);
		fill_rrect(b, cx + 2, ty + 2, cw - 4, rh - 4, 18, fill);
		draw_str(b, cx + 24, ty + (rh - 32) / 2, "模块", 1, C_SUB);
		draw_str(b, cx + 132, ty + (rh - 32) / 2, TARGET_SO, 1,
			 C_DARK);
		draw_status(b, cx + cw - 24, ty + rh / 2, mem_ok);

		/* 基址 */
		ty = cy0 + 2 * (rh + gap);
		fill_rrect(b, cx, ty, cw, rh, 20, border);
		fill_rrect(b, cx + 2, ty + 2, cw - 4, rh - 4, 18, fill);
		draw_str(b, cx + 24, ty + (rh - 32) / 2, "基址", 1, C_SUB);
		if (mem_base)
			snprintf(vbuf, sizeof(vbuf), "0x%llx",
				 (unsigned long long)mem_base);
		else
			snprintf(vbuf, sizeof(vbuf), "--");
		draw_str_r(b, cx + cw - 24, ty + (rh - 32) / 2, vbuf, C_DARK);

		/* 内存大小 */
		ty = cy0 + 3 * (rh + gap);
		fill_rrect(b, cx, ty, cw, rh, 20, border);
		fill_rrect(b, cx + 2, ty + 2, cw - 4, rh - 4, 18, fill);
		draw_str(b, cx + 24, ty + (rh - 32) / 2, "内存大小", 1, C_SUB);
		if (mem_size)
			snprintf(vbuf, sizeof(vbuf), "0x%llx",
				 (unsigned long long)mem_size);
		else
			snprintf(vbuf, sizeof(vbuf), "--");
		draw_str_r(b, cx + cw - 24, ty + (rh - 32) / 2, vbuf, C_DARK);

		/* 手动初始化按钮 */
		fill_rrect(b, cx, 440, cw, 52, 18, 0xFFD9DEFA);
		fill_rrect(b, cx + 2, 442, cw - 4, 48, 16, 0xFFF0F2FD);
		draw_str(b, cx + (cw - 5 * 32) / 2, 450, "重新初始化", 1,
			 0xFF4C5FE0);
	}

	/* 绘制页内容：两列长方格 */
	if (page == 1) {
		static const char *names[7] = {
			"绘制", "骨骼", "方框", "距离",
			"隐藏人机", "武器", "队伍"
		};
		bool master = draw_flags[0];

		draw_str(b, GRID_X, 44, "绘制", 1, C_DARK);
		for (i = 0; i < 7; i++) {
			int col = i % GRID_COLS, row = i / GRID_COLS;
			int x = GRID_X + col * (CELL_W + CELL_GAP_X);
			int y = GRID_Y + row * (CELL_H + CELL_GAP_Y);
			int state;

			if (i == 0)
				state = master ? CELL_ON : CELL_OFF;
			else if (!master)
				state = CELL_DIS;
			else
				state = draw_flags[i] ? CELL_ON : CELL_OFF;
			draw_cell(b, x, y, names[i], state);
		}
	}

	/* 右侧留白，只保留关闭按钮 */
	fill_circle(b, CLOSE_CX, CLOSE_CY, 30, C_CLOSE_E);
	fill_circle(b, CLOSE_CX, CLOSE_CY, 28, C_CLOSE);
	draw_line(b, CLOSE_CX - 10, CLOSE_CY - 10, CLOSE_CX + 10,
		  CLOSE_CY + 10, 4, C_SUB);
	draw_line(b, CLOSE_CX - 10, CLOSE_CY + 10, CLOSE_CX + 10,
		  CLOSE_CY - 10, 4, C_SUB);
}
