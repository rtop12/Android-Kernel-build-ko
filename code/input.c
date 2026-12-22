// SPDX-License-Identifier: GPL-2.0
/*
 * input.c - 触摸与音量键：旁听 input 事件，驱动界面交互
 */

#include "disp_aux.h"

/* ------------------------------------------------------------------ */
/* 触摸：只识别关闭按钮                                                */
/* ------------------------------------------------------------------ */

static struct input_handle *touch_h;
static int t_min_x, t_max_x, t_min_y, t_max_y;
static int t_slot, t_rx, t_ry;
static bool t_active, p_down, p_up;

static DEFINE_SPINLOCK(t_lock);
static struct work_struct t_work;

static int map_coord(int v, int lo, int hi, int out)
{
	if (hi <= lo)
		return v;
	return (int)((long long)(v - lo) * out / (hi - lo));
}

static bool hit_close_ui(int ux, int uy)
{
	int dx = ux - CLOSE_CX, dy = uy - CLOSE_CY;

	return dx * dx + dy * dy <= CLOSE_R * CLOSE_R;
}

/* 原始触摸坐标 -> 屏幕物理坐标 -> 卡片 UI 坐标 */
static bool raw_to_ui(int rx, int ry, int *ux, int *uy)
{
	int sx = map_coord(rx, t_min_x, t_max_x, screen_w);
	int sy = map_coord(ry, t_min_y, t_max_y, screen_h);
	int bx = sx - ui_x, by = sy - ui_y;

	*ux = by;
	*uy = H - 1 - bx;
	return *ux >= 0 && *ux < W && *uy >= 0 && *uy < H;
}

static int tab_at(int ux, int uy)
{
	int i;

	for (i = 0; i < 4; i++) {
		int ty = TAB_Y0 + i * TAB_STEP;

		if (ux >= TAB_X && ux < TAB_X + TAB_W &&
		    uy >= ty && uy < ty + TAB_H)
			return i;
	}
	return -1;
}

/* 命中第几个格子，未命中返回 -1 */
static int cell_at(int ux, int uy)
{
	int dx = ux - GRID_X, dy = uy - GRID_Y;
	int col, row, i;

	if (dx < 0 || dy < 0)
		return -1;
	col = dx / (CELL_W + CELL_GAP_X);
	row = dy / (CELL_H + CELL_GAP_Y);
	if (col >= GRID_COLS || row >= GRID_ROWS)
		return -1;
	if (dx - col * (CELL_W + CELL_GAP_X) >= CELL_W)
		return -1;
	if (dy - row * (CELL_H + CELL_GAP_Y) >= CELL_H)
		return -1;
	i = row * GRID_COLS + col;
	return i < 7 ? i : -1;
}

static void touch_event(struct input_handle *h, unsigned int type,
			unsigned int code, int val)
{
	unsigned long flags;
	bool kick;

	if (h != touch_h || !ui_on || ui_blank)
		return;
	spin_lock_irqsave(&t_lock, flags);
	if (type == EV_ABS) {
		switch (code) {
		case ABS_MT_SLOT:
			t_slot = val;
			break;
		case ABS_MT_TRACKING_ID:
			if (t_slot)
				break;
			if (val >= 0 && !t_active) {
				t_active = true;
				p_down = true;
			} else if (val < 0 && t_active) {
				t_active = false;
				p_up = true;
			}
			break;
		case ABS_MT_POSITION_X:
			if (!t_slot)
				t_rx = val;
			break;
		case ABS_MT_POSITION_Y:
			if (!t_slot)
				t_ry = val;
			break;
		case ABS_X:
			if (!test_bit(ABS_MT_POSITION_X, h->dev->absbit))
				t_rx = val;
			break;
		case ABS_Y:
			if (!test_bit(ABS_MT_POSITION_Y, h->dev->absbit))
				t_ry = val;
			break;
		}
	} else if (type == EV_KEY && code == BTN_TOUCH) {
		if (val && !t_active) {
			t_active = true;
			p_down = true;
		} else if (!val && t_active) {
			t_active = false;
			p_up = true;
		}
	}
	/*
	 * 只在抬起时唤醒工作队列：多点协议 B 里按下那一帧往往先到
	 * TRACKING_ID，X/Y 坐标随后才到，按下时判定会用到上一次的旧坐标，
	 * 导致偶发点不中；抬起时坐标一定已经是最新的。
	 */
	kick = p_up;
	spin_unlock_irqrestore(&t_lock, flags);
	if (kick)
		schedule_work(&t_work);
}

static void touch_work(struct work_struct *w)
{
	unsigned long flags;
	bool up;
	int x, y, ux, uy, tab;

	spin_lock_irqsave(&t_lock, flags);
	up = p_up;
	p_down = p_up = false;
	x = t_rx;
	y = t_ry;
	spin_unlock_irqrestore(&t_lock, flags);

	if (!up || !ui_on || ui_blank)
		return;
	if (!raw_to_ui(x, y, &ux, &uy))
		return;
	if (hit_close_ui(ux, uy)) {
		want_on = false;
		hide_ui();
		return;
	}
	/* 驱动页：手动初始化按钮，强制断开后重新扫描连接 */
	if (page == 0 && ux >= 272 && ux < 872 && uy >= 440 && uy < 492) {
		mutex_lock(&mem_mtx);
		mem_detach();
		mem_attach();
		mutex_unlock(&mem_mtx);
		paint();
		return;
	}
	if (page == 1) {
		int idx = cell_at(ux, uy);

		if (idx >= 0) {
			if (idx == 0) {
				int j;

				/* 总按钮随时可点；关掉时其余全部复位 */
				draw_flags[0] = !draw_flags[0];
				if (!draw_flags[0])
					for (j = 1; j < 7; j++)
						draw_flags[j] = false;
				paint();
			} else if (draw_flags[0]) {
				/* 总按钮开着才允许切换其他格 */
				draw_flags[idx] = !draw_flags[idx];
				paint();
			}
			return;
		}
	}
	tab = tab_at(ux, uy);
	if (tab >= 0 && tab != page) {
		page = tab;
		paint();
	}
}

static bool touch_match(struct input_handler *h, struct input_dev *dev)
{
	if (!test_bit(EV_ABS, dev->evbit))
		return false;
	if (test_bit(ABS_MT_POSITION_X, dev->absbit) &&
	    test_bit(ABS_MT_POSITION_Y, dev->absbit))
		return true;
	return test_bit(ABS_X, dev->absbit) && test_bit(ABS_Y, dev->absbit) &&
	       test_bit(BTN_TOUCH, dev->keybit);
}

static int touch_connect(struct input_handler *h, struct input_dev *dev,
			 const struct input_device_id *id)
{
	struct input_handle *th;
	int ret;

	if (touch_h)
		return -EBUSY;
	th = kzalloc(sizeof(*th), GFP_KERNEL);
	if (!th)
		return -ENOMEM;
	th->dev = dev;
	th->handler = h;
	th->name = "";
	ret = input_register_handle(th);
	if (!ret)
		ret = input_open_device(th);
	if (ret) {
		input_unregister_handle(th);
		kfree(th);
		return ret;
	}
	touch_h = th;
	if (test_bit(ABS_MT_POSITION_X, dev->absbit)) {
		t_min_x = input_abs_get_min(dev, ABS_MT_POSITION_X);
		t_max_x = input_abs_get_max(dev, ABS_MT_POSITION_X);
		t_min_y = input_abs_get_min(dev, ABS_MT_POSITION_Y);
		t_max_y = input_abs_get_max(dev, ABS_MT_POSITION_Y);
	} else {
		t_min_x = input_abs_get_min(dev, ABS_X);
		t_max_x = input_abs_get_max(dev, ABS_X);
		t_min_y = input_abs_get_min(dev, ABS_Y);
		t_max_y = input_abs_get_max(dev, ABS_Y);
	}
	LOG("touch %s x=%d..%d y=%d..%d", dev->name,
	    t_min_x, t_max_x, t_min_y, t_max_y);
	return 0;
}

static void touch_disconnect(struct input_handle *th)
{
	if (th == touch_h)
		touch_h = NULL;
	input_close_device(th);
	input_unregister_handle(th);
	kfree(th);
}

static const struct input_device_id touch_ids[] = {
	{ .flags = INPUT_DEVICE_ID_MATCH_EVBIT, .evbit = { BIT_MASK(EV_ABS) } },
	{ },
};

static struct input_handler touch_handler = {
	.event = touch_event,
	.match = touch_match,
	.connect = touch_connect,
	.disconnect = touch_disconnect,
	.name = "input",
	.id_table = touch_ids,
};

/* ------------------------------------------------------------------ */
/* 音量键：音量+ 显示，音量- 隐藏                                      */
/* ------------------------------------------------------------------ */

#define MAX_KEY_H 16
static struct input_handle *key_hs[MAX_KEY_H];
static int n_key_h;
static struct work_struct key_work;
static int key_req; /* 0 无, 1 显示, 2 隐藏 */

static bool is_key_handle(struct input_handle *h)
{
	int i;

	for (i = 0; i < n_key_h; i++)
		if (key_hs[i] == h)
			return true;
	return false;
}

static void key_event(struct input_handle *h, unsigned int type,
		      unsigned int code, int val)
{
	if (!is_key_handle(h) || type != EV_KEY || val != 1)
		return;
	if (code == KEY_VOLUMEUP) {
		LOG("raw vol+ from %s", h->dev->name);
		key_req = 1;
	} else if (code == KEY_VOLUMEDOWN) {
		LOG("raw vol- from %s", h->dev->name);
		key_req = 2;
	} else {
		return;
	}
	schedule_work(&key_work);
}

static void key_work_fn(struct work_struct *w)
{
	int req = key_req;

	key_req = 0;
	if (req == 1) {
		LOG("key vol+ -> show");
		want_on = true;
		show_ui();
	} else if (req == 2) {
		LOG("key vol- -> hide");
		want_on = false;
		hide_ui();
	}
}

static bool key_match(struct input_handler *h, struct input_dev *dev)
{
	return test_bit(EV_KEY, dev->evbit);
}

static int key_connect(struct input_handler *h, struct input_dev *dev,
		       const struct input_device_id *id)
{
	struct input_handle *kh;
	int ret;

	if (n_key_h >= MAX_KEY_H)
		return -ENOMEM;
	kh = kzalloc(sizeof(*kh), GFP_KERNEL);
	if (!kh)
		return -ENOMEM;
	kh->dev = dev;
	kh->handler = h;
	kh->name = "";
	ret = input_register_handle(kh);
	if (!ret)
		ret = input_open_device(kh);
	if (ret) {
		input_unregister_handle(kh);
		kfree(kh);
		return ret;
	}
	key_hs[n_key_h++] = kh;
	LOG("keys %s", dev->name);
	return 0;
}

static void key_disconnect(struct input_handle *kh)
{
	int i;

	for (i = 0; i < n_key_h; i++) {
		if (key_hs[i] != kh)
			continue;
		key_hs[i] = key_hs[--n_key_h];
		break;
	}
	input_close_device(kh);
	input_unregister_handle(kh);
	kfree(kh);
}

static const struct input_device_id key_ids[] = {
	{ .flags = INPUT_DEVICE_ID_MATCH_EVBIT,
	  .evbit = { BIT_MASK(EV_KEY) } },
	{ },
};

static struct input_handler key_handler = {
	.event = key_event,
	.match = key_match,
	.connect = key_connect,
	.disconnect = key_disconnect,
	.name = "key",
	.id_table = key_ids,
};

/* ------------------------------------------------------------------ */
/* /proc 接口                                                          */
/* ------------------------------------------------------------------ */

/* 注册 handler 并初始化两个工作队列（由 main.c 调用） */
void input_init(void)
{
	INIT_WORK(&t_work, touch_work);
	INIT_WORK(&key_work, key_work_fn);
	if (input_register_handler(&touch_handler))
		ERR("touch handler failed");
	if (input_register_handler(&key_handler))
		ERR("key handler failed");
}

void input_exit(void)
{
	input_unregister_handler(&touch_handler);
	input_unregister_handler(&key_handler);
	cancel_work_sync(&t_work);
	cancel_work_sync(&key_work);
}
