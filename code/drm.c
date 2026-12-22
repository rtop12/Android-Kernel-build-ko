// SPDX-License-Identifier: GPL-2.0
/*
 * drm.c - DRM overlay 显示：打开 card、dumb buffer、atomic 提交、定时维护
 */

#include "disp_aux.h"

int drm_gem_vmap(struct drm_gem_object *obj, struct iosys_map *map);
void drm_gem_vunmap(struct drm_gem_object *obj, struct iosys_map *map);

static struct file *card_fp;
static struct drm_file *drm_fp;
static struct drm_device *drm_dev;
static struct drm_plane *ui_plane;
static struct drm_crtc *ui_crtc;

struct ui_buf buf;
int ui_x, ui_y, screen_w, screen_h;
bool ui_on;
bool ui_blank;
bool want_on = true;
DEFINE_MUTEX(ui_mtx);
struct delayed_work ui_watch;

/* ------------------------------------------------------------------ */
/* DRM                                                                 */
/* ------------------------------------------------------------------ */

int open_card(void)
{
	char path[24];
	int i;

	if (card_fp)
		return 0;
	for (i = 0; i < 4; i++) {
		snprintf(path, sizeof(path), "/dev/dri/card%d", i);
		card_fp = filp_open(path, O_RDWR | O_CLOEXEC, 0);
		if (!IS_ERR(card_fp))
			break;
		card_fp = NULL;
	}
	if (!card_fp)
		return -ENODEV;
	drm_fp = card_fp->private_data;
	if (!drm_fp || !drm_fp->minor || !drm_fp->minor->dev) {
		filp_close(card_fp, NULL);
		card_fp = NULL;
		return -EINVAL;
	}
	drm_dev = drm_fp->minor->dev;
	return 0;
}

static struct drm_plane *find_free_plane_ex(struct drm_plane *exclude)
{
	struct drm_plane *p;

	list_for_each_entry(p, &drm_dev->mode_config.plane_list, head) {
		if (p->type != DRM_PLANE_TYPE_OVERLAY || p == exclude)
			continue;
		if (!(p->possible_crtcs & drm_crtc_mask(ui_crtc)))
			continue;
		if (p->state && p->state->fb)
			continue;
		return p;
	}
	return NULL;
}

static struct drm_plane *find_free_plane(void)
{
	return find_free_plane_ex(NULL);
}

static int pick_target(void)
{
	struct drm_crtc *c;

	list_for_each_entry(c, &drm_dev->mode_config.crtc_list, head) {
		if (c->state && c->state->active && c->state->enable) {
			ui_crtc = c;
			break;
		}
	}
	if (!ui_crtc)
		return -ENODEV;
	ui_plane = find_free_plane();
	if (!ui_plane)
		return -ENODEV;
	screen_w = ui_crtc->state->mode.hdisplay;
	screen_h = ui_crtc->state->mode.vdisplay;
	return 0;
}

static int make_buf(struct ui_buf *b, int w, int h)
{
	struct drm_mode_create_dumb da;
	struct drm_mode_fb_cmd2 fc;
	struct drm_gem_object *obj;
	int ret;

	if (b->fb)
		return 0;
	memset(&da, 0, sizeof(da));
	da.width = w;
	da.height = h;
	da.bpp = 32;
	ret = drm_dev->driver->dumb_create(drm_fp, drm_dev, &da);
	if (ret) {
		ERR("dumb_create: %d", ret);
		return ret;
	}
	b->handle = da.handle;
	b->pitch = da.pitch;
	b->size = da.size;

	obj = drm_gem_object_lookup(drm_fp, b->handle);
	if (obj) {
		ret = drm_gem_vmap(obj, &b->map);
		if (!ret && !iosys_map_is_null(&b->map))
			b->mapped = true;
		drm_gem_object_put(obj);
	}

	memset(&fc, 0, sizeof(fc));
	fc.width = w;
	fc.height = h;
	fc.pixel_format = DRM_FORMAT_ARGB8888;
	fc.handles[0] = b->handle;
	fc.pitches[0] = b->pitch;
	if (drm_dev->mode_config.funcs && drm_dev->mode_config.funcs->fb_create)
		b->fb = drm_dev->mode_config.funcs->fb_create(drm_dev, drm_fp, &fc);
	else
		b->fb = drm_gem_fb_create(drm_dev, drm_fp, &fc);
	if (IS_ERR(b->fb)) {
		ret = PTR_ERR(b->fb);
		b->fb = NULL;
		ERR("fb_create: %d", ret);
		return ret;
	}
	return 0;
}

int drm_commit_overlay(struct drm_plane *pl, struct drm_framebuffer *fb,
		       int x, int y, int w, int h, bool enable)
{
	struct drm_modeset_acquire_ctx ctx;
	struct drm_atomic_state *st;
	struct drm_plane_state *ps;
	struct drm_plane *p;
	int ret, tries = 0;

	drm_modeset_acquire_init(&ctx, 0);
retry:
	st = drm_atomic_state_alloc(drm_dev);
	if (!st) {
		ret = -ENOMEM;
		goto out;
	}
	st->acquire_ctx = &ctx;

	/*
	 * 必须把同 CRTC 上其他显示中的 plane 一并纳入本次提交：
	 * msm/DPU 只会按照本次 atomic state 里的 plane 集合编程硬件，
	 * 只提交自己的 plane 会把 SurfaceFlinger 的图层全部关掉（整屏黑）。
	 */
	list_for_each_entry(p, &drm_dev->mode_config.plane_list, head) {
		struct drm_plane_state *t;

		if (p == pl || !p->state)
			continue;
		if (p->state->crtc != ui_crtc || !p->state->fb)
			continue;
		t = drm_atomic_get_plane_state(st, p);
		if (IS_ERR(t)) {
			ret = PTR_ERR(t);
			goto put;
		}
	}
	ps = drm_atomic_get_plane_state(st, pl);
	if (IS_ERR(ps)) {
		ret = PTR_ERR(ps);
		goto put;
	}

	if (enable) {
		ret = drm_atomic_set_crtc_for_plane(ps, ui_crtc);
		if (ret)
			goto put;
		drm_atomic_set_fb_for_plane(ps, fb);
		/* msm/DPU 仍读取旧字段，新旧两套都写 */
		ps->src_x = 0;
		ps->src_y = 0;
		ps->src_w = w << 16;
		ps->src_h = h << 16;
		ps->crtc_x = x;
		ps->crtc_y = y;
		ps->crtc_w = w;
		ps->crtc_h = h;
		drm_rect_init(&ps->src, 0, 0, w << 16, h << 16);
		drm_rect_init(&ps->dst, x, y, w, h);
		ps->visible = true;
	} else {
		drm_atomic_set_fb_for_plane(ps, NULL);
		ret = drm_atomic_set_crtc_for_plane(ps, NULL);
		if (ret)
			goto put;
		ps->visible = false;
	}

	ret = drm_atomic_commit(st);
	if (!ret) {
		st = NULL;
		goto drop;
	}
	if (ret == -EDEADLK && tries++ < 3) {
		drm_atomic_state_put(st);
		st = NULL;
		drm_modeset_backoff(&ctx);
		goto retry;
	}
	ERR("commit: %d", ret);
put:
	if (st)
		drm_atomic_state_put(st);
drop:
	drm_modeset_drop_locks(&ctx);
out:
	drm_modeset_acquire_fini(&ctx);
	return ret;
}

/* 兼容原调用点：卡片平面走同一套原子提交 */
int commit_plane(bool enable)
{
	return drm_commit_overlay(ui_plane, buf.fb, ui_x, ui_y, H, W, enable);
}

int drm_make_buf(struct ui_buf *b, int w, int h)
{
	return make_buf(b, w, h);
}

void drm_buf_unmap(struct ui_buf *b)
{
	if (!b)
		return;
	if (b->fb && b->mapped && drm_fp) {
		struct drm_gem_object *o = drm_gem_object_lookup(drm_fp, b->handle);

		if (o) {
			drm_gem_vunmap(o, &b->map);
			drm_gem_object_put(o);
		}
	}
	b->mapped = false;
	if (b->fb) {
		drm_framebuffer_put(b->fb);
		b->fb = NULL;
	}
}

struct drm_plane *drm_pick_overlay(struct drm_plane *exclude)
{
	if (!drm_dev || !ui_crtc)
		return NULL;
	return find_free_plane_ex(exclude);
}

struct drm_plane *drm_ui_plane_get(void)
{
	return ui_plane;
}

static int blit(u32 *canvas)
{
	u8 *dst = buf.map.vaddr;
	int x, y;

	if (!buf.mapped)
		return -EINVAL;
	for (y = 0; y < H; y++) {
		for (x = 0; x < W; x++) {
			int bx = H - 1 - y, by = x;
			u32 v = ui_blank ? 0 : canvas[y * W + x];

			*(u32 *)(dst + (size_t)by * buf.pitch +
				 (size_t)bx * 4) = v;
		}
	}
	return 0;
}

/* 重新渲染当前页面并提交 */
int paint_locked(void)
{
	u32 *canvas;
	int ret;

	canvas = vzalloc((size_t)W * H * 4);
	if (!canvas)
		return -ENOMEM;
	render(canvas);
	ret = blit(canvas);
	vfree(canvas);
	if (ret)
		return ret;

	ret = commit_plane(true);
	if (ret)
		ERR("paint commit failed: %d", ret);
	return ret;
}

int paint(void)
{
	int ret;

	mutex_lock(&ui_mtx);
	ret = paint_locked();
	mutex_unlock(&ui_mtx);
	return ret;
}

/* 根据当前方向选择缓冲区、重新渲染、居中并提交 */
static int layout_commit(void)
{
	int ret;

	ret = make_buf(&buf, H, W);
	if (ret)
		return ret;
	ui_x = max(0, (screen_w - H) / 2);
	ui_y = max(0, (screen_h - W) / 2);
	return paint_locked();
}

static int show_ui_locked(void)
{
	int ret;

	ret = open_card();
	if (ret) {
		ERR("open card failed: %d", ret);
		return ret;
	}
	if (!ui_plane) {
		ret = pick_target();
		if (ret) {
			ERR("pick target failed: %d", ret);
			return ret;
		}
	} else {
		struct drm_plane_state *ps = READ_ONCE(ui_plane->state);

		if (ps && ps->fb && ps->fb != buf.fb) {
			struct drm_plane *np = find_free_plane();

			if (np)
				ui_plane = np;
		}
	}
	ui_blank = false;
	ret = layout_commit();
	if (!ret) {
		ui_on = true;
		LOG("shown plane=%u", ui_plane->base.id);
	} else {
		ERR("show failed: %d", ret);
	}
	return ret;
}

int show_ui(void)
{
	int ret;

	mutex_lock(&ui_mtx);
	ret = show_ui_locked();
	mutex_unlock(&ui_mtx);
	return ret;
}

void watch_work(struct work_struct *w)
{
	struct drm_plane_state *ps;

	mutex_lock(&ui_mtx);
	/* 期望显示但当前未显示（之前失败过）：重试 */
	if (want_on && !ui_on && ui_plane)
		show_ui_locked();

	if (ui_on && ui_plane && !ui_blank) {
		/* 分辨率切换：更新屏幕尺寸并重新居中 */
		if (ui_crtc && ui_crtc->state) {
			int nw = ui_crtc->state->mode.hdisplay;
			int nh = ui_crtc->state->mode.vdisplay;

			if (nw > 0 && nh > 0 &&
			    (nw != screen_w || nh != screen_h)) {
				screen_w = nw;
				screen_h = nh;
				layout_commit();
				goto out;
			}
		}
		ps = READ_ONCE(ui_plane->state);
		if (!ps || ps->fb != buf.fb || ps->crtc != ui_crtc) {
			struct drm_plane *np = find_free_plane_ex(ui_plane);

			if (ps && ps->fb && ps->fb != buf.fb) {
				if (!np)
					goto out;
				LOG("plane %u stolen, switch to %u",
				    ui_plane->base.id, np->base.id);
				ui_plane = np;
			} else if (np) {
				LOG("plane %u cleared, switch to %u",
				    ui_plane->base.id, np->base.id);
				ui_plane = np;
			}
			if (commit_plane(true))
				ERR("reapply failed");
		}
	}
out:
	mutex_unlock(&ui_mtx);
	schedule_delayed_work(&ui_watch, msecs_to_jiffies(300));
}

int hide_ui(void)
{
	int ret = 0;

	mutex_lock(&ui_mtx);
	if (ui_on && !ui_blank) {
		ui_blank = true;
		ret = paint_locked();
		LOG("hidden");
	}
	mutex_unlock(&ui_mtx);
	return ret;
}

/* 卸载时收尾：关 plane、解映射、关 card */
void drm_cleanup(void)
{
	mutex_lock(&ui_mtx);
	if (ui_on) {
		commit_plane(false);
		ui_on = false;
	}
	if (buf.fb && buf.mapped) {
		struct drm_gem_object *o = drm_gem_object_lookup(drm_fp,
								 buf.handle);

		if (o) {
			drm_gem_vunmap(o, &buf.map);
			drm_gem_object_put(o);
		}
	}
	if (card_fp) {
		filp_close(card_fp, NULL);
		card_fp = NULL;
	}
	mutex_unlock(&ui_mtx);
}
