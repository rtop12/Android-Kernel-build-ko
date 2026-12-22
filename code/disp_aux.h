/* SPDX-License-Identifier: GPL-2.0 */
/*
 * disp_aux.h - 公共头：内核头文件、界面尺寸/配色、跨文件共享的状态与接口
 *
 * 模块划分：
 *   main.c  模块入口与卸载收尾
 *   drm.c   DRM overlay：dumb buffer、atomic 提交、显隐与定时维护
 *   ui.c    界面绘制：绘图原语、字库排版、驱动页/绘制页渲染
 *   mem.c   读内存：定位目标进程 libUE4.so，沿页表直接读共享物理页（不 pin、不触发缺页）
 *   input.c 触摸与音量键事件
 */
#ifndef _DISP_AUX_H
#define _DISP_AUX_H

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/file.h>
#include <linux/mm.h>
#include <linux/mman.h>
#include <linux/uaccess.h>
#include <linux/jiffies.h>
#include <linux/iosys-map.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/string.h>
#include <linux/err.h>
#include <linux/cred.h>
#include <linux/input.h>
#include <linux/workqueue.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/minmax.h>
#include <linux/sched/signal.h>
#include <linux/mmap_lock.h>
#include <linux/rcupdate.h>
#include <linux/highmem.h>

#include <drm/drm_device.h>
#include <drm/drm_drv.h>
#include <drm/drm_file.h>
#include <drm/drm_mode_config.h>
#include <drm/drm_plane.h>
#include <drm/drm_crtc.h>
#include <drm/drm_connector.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_atomic.h>
#include <drm/drm_atomic_uapi.h>
#include <drm/drm_blend.h>
#include <drm/drm_modeset_lock.h>
#include <drm/drm_rect.h>
#include <drm/drm_fourcc.h>
#include <uapi/drm/drm.h>
#include <uapi/drm/drm_mode.h>

#define LOG(fmt, ...) do { } while (0)
#define ERR(fmt, ...) do { } while (0)

/* ------------------------------------------------------------------ */
/* 卡片尺寸与配色                                                      */
/* ------------------------------------------------------------------ */

#define W 920
#define H 540
#define RAD 48

#define CLOSE_CX (W - 64)
#define CLOSE_CY 64
#define CLOSE_R 34

#define SIDE_W 240
#define TAB_X 16
#define TAB_W 208
#define TAB_Y0 140
#define TAB_H 84
#define TAB_STEP 96

/* 绘制页：一排两个长方格，每格对应一个功能 */
#define GRID_X 272
#define GRID_Y 100
#define GRID_COLS 2
#define GRID_ROWS 4
#define CELL_W 292
#define CELL_H 92
#define CELL_GAP_X 16
#define CELL_GAP_Y 10
#define CELL_R 20

/* 白底卡片 + 轻微透明 */
#define C_TOP       0xFAFFFFFF
#define C_BOT       0xFAF4F6FC
#define C_EDGE      0xFFE2E6F2
#define C_SIDE      0xFAF5F6FC
#define C_LINE      0xFFE8EBF4
#define C_DARK      0xFF101828
#define C_SUB       0xFF667085
#define C_ACC1      0xFF6C5CE7
#define C_ACC2      0xFF3B82F6
#define C_ICON_OFF  0xFF98A2B3
#define C_CLOSE     0xFFF3F5FB
#define C_CLOSE_E   0xFFE1E5F0

/* ------------------------------------------------------------------ */
/* DRM 显示缓冲（drm.c）                                               */
/* ------------------------------------------------------------------ */

struct ui_buf {
	struct drm_framebuffer *fb;
	u32 handle, pitch;
	u64 size;
	bool mapped;
	struct iosys_map map;
};

extern struct ui_buf buf;
extern int ui_x, ui_y, screen_w, screen_h;
extern bool ui_on;
extern bool ui_blank;
extern bool want_on;
extern struct mutex ui_mtx;
extern struct delayed_work ui_watch;

int open_card(void);
int commit_plane(bool enable);
int paint_locked(void);
int paint(void);
int show_ui(void);
int hide_ui(void);
void watch_work(struct work_struct *w);
void drm_cleanup(void);

/* ------------------------------------------------------------------ */
/* 界面状态与渲染（ui.c）                                              */
/* ------------------------------------------------------------------ */

extern bool draw_flags[7];
extern int page;
void render(u32 *b);

/* ------------------------------------------------------------------ */
/* DRM 通用入口（drm.c）：给 esp 用的独立 overlay 平面                 */
/* ------------------------------------------------------------------ */

struct drm_plane;
int drm_make_buf(struct ui_buf *b, int w, int h);
void drm_buf_unmap(struct ui_buf *b);
struct drm_plane *drm_pick_overlay(struct drm_plane *exclude);
struct drm_plane *drm_ui_plane_get(void);
int drm_commit_overlay(struct drm_plane *pl, struct drm_framebuffer *fb,
		       int x, int y, int w, int h, bool enable);

/* ------------------------------------------------------------------ */
/* 人物绘制（esp.c）                                                   */
/* ------------------------------------------------------------------ */

unsigned int esp_ent_count(void);
unsigned int esp_fps_x10(void);
int esp_init(void);
void esp_exit(void);

/* ------------------------------------------------------------------ */
/* 读内存（mem.c）                                                     */
/* ------------------------------------------------------------------ */

/* 目标进程与模块名（界面展示与扫描共用） */
#define TARGET_COMM "com.tencent.tmgp.dfm"
#define TARGET_SO   "libUE4.so"

extern bool mem_proc;
extern bool mem_ok;
extern unsigned long mem_base;
extern unsigned long mem_end;
extern u64 mem_size;
extern struct mutex mem_mtx;
extern struct delayed_work mem_watch;

int mem_read(u64 va, void *buf, int len);
void mem_attach(void);
void mem_detach(void);
void mem_work_fn(struct work_struct *w);

/* ------------------------------------------------------------------ */
/* 输入（input.c）                                                     */
/* ------------------------------------------------------------------ */

void input_init(void);
void input_exit(void);

#endif /* _DISP_AUX_H */
