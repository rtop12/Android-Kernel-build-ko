/* SPDX-License-Identifier: GPL-2.0 */
/*
 * esp_test.c - 主机侧验证 esp_draw.h（与 .ko 里跑的是同一份绘制代码）
 *
 * 复现 esp.c 的完整链路：横屏画布 2400x1080 -> 旋转写进 1080x2400 的
 * 面板缓冲（bx = 1080-1-y, by = x，和 drm.c/esp.c 完全同一套约定）-> 出图。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "../esp_draw.h"

#define PANEL_W 1080
#define PANEL_H 2400
#define CANVAS_W PANEL_H	/* 横屏宽 = 面板高 */
#define CANVAS_H PANEL_W	/* 横屏高 = 面板宽 */

static int g_fail, g_pass;

#define CHECK(cond, msg) do {					\
	if (cond) { printf("  ok   %s\n", msg); g_pass++; }	\
	else { printf("  FAIL %s\n", msg); g_fail++; }		\
} while (0)

static ed_u32 *canvas;
static ed_u32 *panel;

static void build_demo(struct ed_ent *ents, struct ed_cam *cam)
{
	static const char *names[6] = { "ALPHA", "BRAVO", "CHARLIE", "DELTA", "ECHO", "FOXTROT" };
	static const char *guns[6] = { "M4A1", "AK12", "M250", "SMG45", "M14", "K416" };
	int i;

	memset(cam, 0, sizeof(*cam));
	cam->pos.z = 180.0f;
	cam->yaw = 0.30f;
	cam->pitch = -0.05f;
	cam->fov = 95.0f;
	cam->w = CANVAS_W;
	cam->h = CANVAS_H;

	for (i = 0; i < 6; i++) {
		float ang = cam->yaw - 0.6f + (float)i * 0.22f;
		float rad = 900.0f + (float)(i % 3) * 420.0f;
		struct ed_ent *e = &ents[i];

		memset(e, 0, sizeof(*e));
		e->valid = 1;
		e->feet.x = rad * ed_cosf(ang);
		e->feet.y = rad * ed_sinf(ang);
		e->feet.z = 0.0f;
		e->head = e->feet;
		e->head.z += 180.0f;
		e->hp = 100.0f - (float)(i * 17 % 80);
		e->max_hp = 100.0f;
		e->team = (i == 1) ? 0 : 1;
		e->is_bot = 1;
		strncpy(e->name, names[i], sizeof(e->name) - 1);
		strncpy(e->weapon, guns[i], sizeof(e->weapon) - 1);

		/* 与 esp_bones_interp 同款插值 */
		{
			static const float yf[ED_BONES] = { 0.00f, 0.10f, 0.28f, 0.62f, 0.30f, 0.30f, 0.30f, 0.90f, 0.98f, 0.98f };
			static const float xf[ED_BONES] = { 0.00f, 0.00f, 0.00f, 0.00f, -0.20f, -0.20f, 0.20f, 0.00f, -0.12f, 0.12f };
			float dx = e->head.x - e->feet.x, dy = e->head.y - e->feet.y;
			int k;

			for (k = 0; k < ED_BONES; k++) {
				e->bone[k].x = e->feet.x + dx * yf[k] + dy * xf[k];
				e->bone[k].y = e->feet.y + dy * yf[k] - dx * xf[k];
				e->bone[k].z = e->feet.z + (e->head.z - e->feet.z) * (1.0f - yf[k]);
			}
			e->bone_ok = (1u << ED_BONES) - 1u;
		}
	}
}

/* 与 esp.c esp_blit 完全一致的旋转：画布(y,x) -> 面板(gw-1-y, x) */
static void rotate_to_panel(void)
{
	int x, y;

	for (y = 0; y < CANVAS_H; y++) {
		int bx = CANVAS_H - 1 - y;

		for (x = 0; x < CANVAS_W; x++) {
			ed_u32 v = canvas[(size_t)y * CANVAS_W + x];
			panel[(size_t)x * PANEL_W + bx] = v;
		}
	}
}

static void dump_ppm(const char *path)
{
	FILE *f = fopen(path, "wb");
	int x, y;

	if (!f) { printf("  写 %s 失败\n", path); g_fail++; return; }
	fprintf(f, "P6\n%d %d\n255\n", PANEL_W, PANEL_H);
	for (y = 0; y < PANEL_H; y++) {
		for (x = 0; x < PANEL_W; x++) {
			ed_u32 c = panel[(size_t)y * PANEL_W + x];
			unsigned char rgb[3];

			if (c) {	/* 叠加层：直接取色 */
				rgb[0] = (unsigned char)((c >> 16) & 255);
				rgb[1] = (unsigned char)((c >> 8) & 255);
				rgb[2] = (unsigned char)(c & 255);
			} else {	/* 空像素：铺一层模拟游戏画面 */
				int gx = x * 255 / PANEL_W, gy = y * 255 / PANEL_H;

				rgb[0] = (unsigned char)(26 + gy / 7);
				rgb[1] = (unsigned char)(34 + gx / 9);
				rgb[2] = (unsigned char)(48 + (gx + gy) / 12);
			}
			fwrite(rgb, 1, 3, f);
		}
	}
	fclose(f);
	printf("  已写出 %s (%dx%d)\n", path, PANEL_W, PANEL_H);
}

int main(void)
{
	struct ed_ent ents[6];
	struct ed_cam cam;
	struct ed_canvas cv;
	struct ed_style st;
	int i, drawn = 0, nonempty = 0;

	canvas = calloc((size_t)CANVAS_W * CANVAS_H, sizeof(ed_u32));
	panel = calloc((size_t)PANEL_W * PANEL_H, sizeof(ed_u32));
	if (!canvas || !panel) { printf("内存分配失败\n"); return 1; }

	memset(&cv, 0, sizeof(cv));
	cv.px = canvas;
	cv.w = CANVAS_W;
	cv.h = CANVAS_H;
	cv.stride = CANVAS_W;

	printf("[1] 投影\n");
	build_demo(ents, &cam);
	{
		float sx = 0, sy = 0, d = 0;
		struct ed_v3 fwd = { 100.0f, 0, 0 };
		struct ed_cam c0 = cam;

		c0.pos.x = c0.pos.y = c0.pos.z = 0;
		c0.yaw = c0.pitch = 0;
		CHECK(ed_project(&c0, fwd, &sx, &sy, &d) == 1, "正前方可投影");
		CHECK(fabsf(sx - CANVAS_W * 0.5f) < 0.6f && fabsf(sy - CANVAS_H * 0.5f) < 0.6f,
		      "正前方落在画布中心");
		fwd.x = -100.0f;
		CHECK(ed_project(&c0, fwd, &sx, &sy, &d) == 0, "背后目标被剔除");
	}

	printf("[2] 单实体绘制\n");
	ed_clear(&cv);
	memset(&st, 0, sizeof(st));
	st.box = st.bones = st.dist = st.weapon = st.team_color = 1;
	st.enemy = ED_RGBA(255, 76, 76, 235);
	st.mate = ED_RGBA(86, 190, 255, 235);
	ed_draw_ent(&cv, &cam, &ents[0], &st);
	CHECK(ed_dirty(&cv), "画布出现脏区");
	{
		struct ed_box b;

		CHECK(ed_box_of(&cam, &ents[0], &b) == 1, "实体落在视锥内");
		CHECK(b.x > 0 && b.x + b.w < CANVAS_W && b.y > 0 && b.y + b.h < CANVAS_H,
		      "包围盒在画布范围内");
		CHECK(b.dist > 5.0f && b.dist < 900.0f, "距离换算在合理区间");
	}
	for (i = 0; i < CANVAS_W * CANVAS_H; i++)
		if (canvas[i]) nonempty++;
	CHECK(nonempty > 800, "单实体有足够像素（框+骨+字）");

	printf("[3] 整帧 6 人\n");
	ed_clear(&cv);
	for (i = 0; i < 6; i++) {
		ed_draw_ent(&cv, &cam, &ents[i], &st);
		drawn++;
	}
	printf("  脏区: (%d,%d)-(%d,%d)\n", cv.dx0, cv.dy0, cv.dx1, cv.dy1);
	CHECK(ed_dirty(&cv), "整帧有脏区");
	CHECK(cv.dx1 - cv.dx0 < CANVAS_W && cv.dy1 - cv.dy0 < CANVAS_H, "脏区收敛");

	printf("[4] 旋转到面板并出图\n");
	rotate_to_panel();
	dump_ppm("out_esp_panel.ppm");
	{
		int painted = 0;

		for (i = 0; i < PANEL_W * PANEL_H; i++)
			if (panel[i]) painted++;
		printf("  面板非空像素: %d\n", painted);
		CHECK(painted > 3000, "旋转后叠加层像素足够");
	}

	free(canvas);
	free(panel);
	printf("\n结果: %d 通过, %d 失败（绘制实体 %d）\n", g_pass, g_fail, drawn);
	return g_fail ? 1 : 0;
}
