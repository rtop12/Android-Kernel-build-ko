// SPDX-License-Identifier: GPL-2.0
/*
 * esp.c - 全内核人物绘制
 *
 * 数据流：
 *   mem_read() 只读直读 libUE4.so -> 解出镜头与实体数组 -> 投影到横屏画布
 *   -> 按 drm.c 的旋转方式写进独立 dumb buffer -> atomic 提交到 overlay 平面
 *
 * 同时维护一块驱动共享内存 esp_shm（seqlock 快照），/proc/disp_aux_esp 可读，
 * 界面「驱动」页直接显示实体数，全部在内核侧完成，没有用户态进程。
 */
#include "disp_aux.h"
#include "esp_draw.h"

#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/ktime.h>

/* ------------------------------------------------------------------ */
/* 可调参数：偏移全部用 insmod 注入                                    */
/* ------------------------------------------------------------------ */

static int esp_demo = 1;
module_param(esp_demo, int, 0644);
MODULE_PARM_DESC(esp_demo, "1=画内置假人，先验证链路；0=读真实游戏内存");

static int esp_fps = 30;
module_param(esp_fps, int, 0644);
MODULE_PARM_DESC(esp_fps, "ESP 刷新率（5..60）");

static unsigned long off_gworld;
static unsigned long off_level;
static unsigned long off_local;
static unsigned long off_camera;
static unsigned long off_cam_pos;
static unsigned long off_cam_rot;
static unsigned long off_cam_fov;
static unsigned long off_local_team;
static unsigned long off_actors;
static unsigned long off_actor_count;
static unsigned long off_actor_pos;
static unsigned long off_actor_hp;
static unsigned long off_actor_maxhp;
static unsigned long off_actor_team;
static unsigned long off_actor_name;
static unsigned long off_actor_weapon;
static unsigned long off_actor_bones;
static unsigned long off_bone_stride;
static unsigned long off_bone_pos;

module_param(off_gworld, ulong, 0444);
module_param(off_level, ulong, 0444);
module_param(off_local, ulong, 0444);
module_param(off_camera, ulong, 0444);
module_param(off_cam_pos, ulong, 0444);
module_param(off_cam_rot, ulong, 0444);
module_param(off_cam_fov, ulong, 0444);
module_param(off_local_team, ulong, 0444);
module_param(off_actors, ulong, 0444);
module_param(off_actor_count, ulong, 0444);
module_param(off_actor_pos, ulong, 0444);
module_param(off_actor_hp, ulong, 0444);
module_param(off_actor_maxhp, ulong, 0444);
module_param(off_actor_team, ulong, 0444);
module_param(off_actor_name, ulong, 0444);
module_param(off_actor_weapon, ulong, 0444);
module_param(off_actor_bones, ulong, 0444);
module_param(off_bone_stride, ulong, 0444);
module_param(off_bone_pos, ulong, 0444);

/* ------------------------------------------------------------------ */
/* 驱动共享内存                                                        */
/* ------------------------------------------------------------------ */

#define ESP_SHM_MAGIC 0x45535031u	/* "ESP1" */

struct esp_shm {
	u32 magic;
	u32 seq;		/* 奇数 = 正在写 */
	u32 count;
	u32 fps10;
	u32 commits;
	u64 base;
	u64 screen[2];
	struct ed_cam cam;
	struct ed_ent ents[ED_MAX_ENTS];
};

static struct esp_shm *esp_shm;
static DEFINE_MUTEX(esp_mtx);

static void esp_publish(const struct ed_cam *cam, const struct ed_ent *ents, int n)
{
	u32 i;

	if (!esp_shm)
		return;
	esp_shm->seq++;
	smp_wmb();
	esp_shm->count = (u32)n;
	esp_shm->base = mem_base;
	esp_shm->screen[0] = (u64)screen_w;
	esp_shm->screen[1] = (u64)screen_h;
	memcpy(&esp_shm->cam, cam, sizeof(*cam));
	for (i = 0; i < (u32)n && i < ED_MAX_ENTS; i++)
		memcpy(&esp_shm->ents[i], &ents[i], sizeof(ents[i]));
	smp_wmb();
	esp_shm->seq++;
}

unsigned int esp_ent_count(void)
{
	return esp_shm ? esp_shm->count : 0;
}

unsigned int esp_fps_x10(void)
{
	return esp_shm ? esp_shm->fps10 : 0;
}

/* ------------------------------------------------------------------ */
/* 独立 overlay 平面                                                  */
/* ------------------------------------------------------------------ */

static struct ui_buf ebuf;
static struct drm_plane *eplane;
static ed_u32 *ecanvas;
static int gw, gh;		/* 横屏画布宽高 */
static int eplane_on;
static int last_drawn;
static struct delayed_work esp_watch;

static int prev_x0, prev_y0, prev_x1, prev_y1;

static void esp_blit(struct ed_canvas *cv)
{
	u8 *dst = ebuf.map.vaddr;
	int x, y, x0, y0, x1, y1;

	if (!ebuf.mapped || !ecanvas)
		return;
	if (ed_dirty(cv)) {
		x0 = cv->dx0; y0 = cv->dy0; x1 = cv->dx1; y1 = cv->dy1;
	} else {
		x0 = y0 = 0;
		x1 = y1 = -1;
	}
	/* 并上上一帧画过的范围，旧框才会被透明像素擦掉 */
	if (prev_x1 >= prev_x0) {
		if (prev_x0 < x0) x0 = prev_x0;
		if (prev_y0 < y0) y0 = prev_y0;
		if (prev_x1 > x1) x1 = prev_x1;
		if (prev_y1 > y1) y1 = prev_y1;
	}
	if (x0 < 0) x0 = 0;
	if (y0 < 0) y0 = 0;
	if (x1 > gw - 1) x1 = gw - 1;
	if (y1 > gh - 1) y1 = gh - 1;
	prev_x0 = cv->dx0; prev_y0 = cv->dy0;
	prev_x1 = cv->dx1; prev_y1 = cv->dy1;
	if (x0 > x1 || y0 > y1)
		return;
	for (y = y0; y <= y1; y++) {
		int bx = gh - 1 - y;	/* 与 ui.c 同一个旋转约定 */

		for (x = x0; x <= x1; x++) {
			ed_u32 v = ecanvas[(size_t)y * gw + x];

			*(u32 *)(dst + (size_t)x * ebuf.pitch + (size_t)bx * 4) = v;
		}
	}
}

static int esp_prepare(void)
{
	int ret;

	if (ecanvas && ebuf.fb && eplane)
		return 0;
	if (screen_w <= 0 || screen_h <= 0)
		return -ENODEV;

	gw = screen_h;
	gh = screen_w;
	if (!eplane) {
		struct drm_plane *ex = drm_ui_plane_get();

		eplane = drm_pick_overlay(ex);
		if (!eplane)
			return -ENODEV;
	}
	ret = drm_make_buf(&ebuf, gh, gw);
	if (ret)
		return ret;
	if (!ecanvas) {
		ecanvas = vzalloc((size_t)gh * gw * sizeof(ed_u32));
		if (!ecanvas)
			return -ENOMEM;
	}
	return 0;
}

static void esp_blank(void)
{
	if (!eplane || !eplane_on)
		return;
	drm_commit_overlay(eplane, ebuf.fb, 0, 0, gh, gw, false);
	eplane_on = 0;
	last_drawn = 0;
	prev_x0 = prev_y0 = 0;
	prev_x1 = prev_y1 = -1;
}

/* ------------------------------------------------------------------ */
/* 读内存（沿用 mem.c 的 follow_pte 直读）                             */
/* ------------------------------------------------------------------ */

static int esp_rd(u64 va, void *buf, int len)
{
	if (!va || !mem_ok || !mem_proc)
		return -1;
	return mem_read(va, buf, len);
}

static int esp_rd64(u64 va, u64 *out)
{
	return esp_rd(va, out, sizeof(*out)) ? -1 : 0;
}

static int esp_rd32(u64 va, u32 *out)
{
	return esp_rd(va, out, sizeof(*out)) ? -1 : 0;
}

static int esp_rd_f32(u64 va, float *out)
{
	return esp_rd(va, out, sizeof(*out)) ? -1 : 0;
}

static int esp_rd_v3(u64 va, struct ed_v3 *out)
{
	float v[3];

	if (esp_rd(va, v, sizeof(v)))
		return -1;
	out->x = v[0];
	out->y = v[1];
	out->z = v[2];
	return 0;
}

/* FString: {u16 *data; int num; int max} */
static void esp_rd_name(u64 va, char *out, int cap)
{
	u64 data = 0;
	u32 num = 0;
	int i;

	out[0] = 0;
	if (!va || esp_rd64(va, &data) || esp_rd32(va + 8, &num))
		return;
	if (!data || num <= 1 || num > 32)
		return;
	for (i = 0; i < (int)num - 1 && i < cap - 1; i++) {
		u16 ch = 0;

		if (esp_rd(data + (u64)i * 2, &ch, 2))
			break;
		out[i] = (ch < 0x80) ? (char)ch : '?';
	}
	out[i] = 0;
	if (!out[0])
		strscpy(out, "PLAYER", cap);
}

/* ------------------------------------------------------------------ */
/* 实体骨架：真实骨骼读不到时按身高插值                                */
/* ------------------------------------------------------------------ */

static void esp_bones_interp(struct ed_ent *e)
{
	static const float yf[ED_BONES] = {
		0.00f, 0.10f, 0.28f, 0.62f, 0.30f, 0.30f, 0.30f, 0.90f, 0.98f, 0.98f
	};
	static const float xf[ED_BONES] = {
		0.00f, 0.00f, 0.00f, 0.00f, -0.20f, -0.20f, 0.20f, 0.00f, -0.12f, 0.12f
	};
	float dx = e->head.x - e->feet.x;
	float dy = e->head.y - e->feet.y;
	int i;

	for (i = 0; i < ED_BONES; i++) {
		e->bone[i].x = e->feet.x + dx * yf[i] + dy * xf[i];
		e->bone[i].y = e->feet.y + dy * yf[i] - dx * xf[i];
		e->bone[i].z = e->feet.z + (e->head.z - e->feet.z) * (1.0f - yf[i]);
	}
	e->bone_ok = (1u << ED_BONES) - 1u;
}

static void esp_bones_real(struct ed_ent *e, u64 actor)
{
	int i;

	if (!off_actor_bones || !off_bone_stride || !off_bone_pos)
		return;
	for (i = 0; i < ED_BONES; i++) {
		u64 va = 0;

		if (esp_rd64(actor + off_actor_bones, &va) || !va)
			return;
		va += (u64)i * off_bone_stride + off_bone_pos;
		if (esp_rd_v3(va, &e->bone[i]))
			return;
		e->bone_ok |= (1u << i);
	}
}

/* ------------------------------------------------------------------ */
/* 扫描                                                                */
/* ------------------------------------------------------------------ */

static int esp_is_bot(const char *name)
{
	return !strncmp(name, "BOT", 3) || !strncmp(name, "Bot", 3) ||
	       !strncmp(name, "AI", 2);
}

static int esp_scan_demo(struct ed_ent *out, int cap, struct ed_cam *cam)
{
	static const char *names[6] = { "ALPHA", "BRAVO", "CHARLIE",
					"DELTA", "ECHO", "FOXTROT" };
	static const char *guns[6] = { "M4A1", "AK12", "M250", "SMG45",
				       "M14", "K416" };
	u64 ms = ktime_to_ms(ktime_get());
	float t = (float)(ms % 30000) * 0.0002094f;
	int i, n = 6;

	if (n > cap)
		n = cap;
	memset(cam, 0, sizeof(*cam));
	cam->pos.x = 0;
	cam->pos.y = 0;
	cam->pos.z = 180.0f;
	cam->yaw = 0.30f;
	cam->pitch = -0.05f;
	cam->fov = 95.0f;
	cam->w = gw;
	cam->h = gh;
	for (i = 0; i < n; i++) {
		float ang = cam->yaw - 0.6f + (float)i * 0.22f + 0.18f * ed_sinf(t);
		float rad = 900.0f + (float)(i % 3) * 420.0f;
		struct ed_ent *e = &out[i];

		memset(e, 0, sizeof(*e));
		e->valid = 1;
		e->feet.x = cam->pos.x + rad * ed_cosf(ang);
		e->feet.y = cam->pos.y + rad * ed_sinf(ang);
		e->feet.z = 0.0f;
		e->head = e->feet;
		e->head.z += 180.0f;
		e->hp = 100.0f - (float)((i * 17) % 80);
		e->max_hp = 100.0f;
		e->team = (i == 1) ? 0 : 1;
		e->is_bot = 1;
		strscpy(e->name, names[i], sizeof(e->name));
		strscpy(e->weapon, guns[i], sizeof(e->weapon));
		esp_bones_interp(e);
	}
	return n;
}

static int esp_scan_mem(struct ed_ent *out, int cap, struct ed_cam *cam)
{
	u64 base = mem_base, gworld = 0, level = 0, lp = 0, cm = 0;
	u64 arr = 0, actor;
	u32 count = 0, i, lteam = 0;
	float fov = 90.0f;
	int n = 0;

	if (!mem_ok || !base)
		return 0;
	if (!off_gworld || !off_level || !off_actors)
		return 0;
	if (esp_rd64(base + off_gworld, &gworld) || !gworld)
		return 0;
	if (esp_rd64(gworld + off_level, &level) || !level)
		return 0;
	if (esp_rd64(gworld + off_local, &lp) || !lp)
		return 0;
	if (esp_rd64(lp + off_camera, &cm) || !cm)
		return 0;

	memset(cam, 0, sizeof(*cam));
	if (esp_rd_v3(cm + off_cam_pos, &cam->pos))
		return 0;
	if (off_cam_rot) {
		float rot[3];

		if (!esp_rd(cm + off_cam_rot, rot, sizeof(rot))) {
			cam->pitch = rot[0] * 0.0174532925f;
			cam->yaw = rot[1] * 0.0174532925f;
		}
	}
	if (off_cam_fov)
		esp_rd_f32(cm + off_cam_fov, &fov);
	if (fov < 30.0f || fov > 170.0f)
		fov = 90.0f;
	cam->fov = fov;
	cam->w = gw;
	cam->h = gh;
	if (off_local_team)
		esp_rd32(lp + off_local_team, &lteam);

	if (esp_rd64(level + off_actors, &arr) || !arr)
		return 0;
	if (esp_rd32(level + off_actor_count, &count) || !count || count > 1024)
		return 0;

	for (i = 0; i < count && n < cap; i++) {
		struct ed_ent *e = &out[n];

		if (esp_rd64(arr + (u64)i * 8, &actor) || !actor)
			continue;
		memset(e, 0, sizeof(*e));
		if (esp_rd_v3(actor + off_actor_pos, &e->feet))
			continue;
		e->head = e->feet;
		e->head.z += 180.0f;
		if (off_actor_hp)
			esp_rd_f32(actor + off_actor_hp, &e->hp);
		if (off_actor_maxhp)
			esp_rd_f32(actor + off_actor_maxhp, &e->max_hp);
		if (e->max_hp < 1.0f)
			e->max_hp = 100.0f;
		if (off_actor_team) {
			u32 tv = 0;

			if (!esp_rd32(actor + off_actor_team, &tv))
				e->team = (int)tv;
		}
		e->team = (e->team == (int)lteam) ? 0 : 1;
		if (off_actor_name)
			esp_rd_name(actor + off_actor_name, e->name, sizeof(e->name));
		if (off_actor_weapon)
			esp_rd_name(actor + off_actor_weapon, e->weapon,
				    sizeof(e->weapon));
		e->is_bot = esp_is_bot(e->name);
		esp_bones_real(e, actor);
		if (!e->bone_ok)
			esp_bones_interp(e);
		e->valid = 1;
		n++;
	}
	return n;
}

/* ------------------------------------------------------------------ */
/* 一帧                                                                */
/* ------------------------------------------------------------------ */

static struct ed_ent frame_ents[ED_MAX_ENTS];
static struct ed_cam frame_cam;

static int esp_draw_frame(void)
{
	struct ed_style st;
	struct ed_canvas cv;
	int i, n, drew = 0;

	if (!draw_flags[0]) {
		esp_blank();
		return 0;
	}
	if (esp_prepare())
		return -ENODEV;

	memset(&frame_cam, 0, sizeof(frame_cam));
	n = esp_demo ? esp_scan_demo(frame_ents, ED_MAX_ENTS, &frame_cam)
		     : esp_scan_mem(frame_ents, ED_MAX_ENTS, &frame_cam);

	memset(&st, 0, sizeof(st));
	st.box = draw_flags[2];
	st.bones = draw_flags[1];
	st.dist = draw_flags[3];
	st.weapon = draw_flags[5];
	st.team_color = draw_flags[6];
	st.enemy = ED_RGBA(255, 76, 76, 235);
	st.mate = ED_RGBA(86, 190, 255, 235);

	memset(&cv, 0, sizeof(cv));
	cv.px = ecanvas;
	cv.w = gw;		/* 横屏画布：宽 = 面板高 */
	cv.h = gh;		/* 高 = 面板宽 */
	cv.stride = gw;
	ed_clear(&cv);

	for (i = 0; i < n; i++) {
		struct ed_ent *e = &frame_ents[i];

		if (!e->valid)
			continue;
		if (draw_flags[4] && e->is_bot)
			continue;	/* 隐藏人机 */
		ed_draw_ent(&cv, &frame_cam, e, &st);
		drew++;
	}

	esp_blit(&cv);
	if (drm_commit_overlay(eplane, ebuf.fb, 0, 0, gh, gw, true))
		return -EIO;
	eplane_on = 1;
	last_drawn = drew;
	if (esp_shm) {
		esp_shm->commits++;
		esp_shm->fps10 = (u32)esp_fps * 10u;
	}
	esp_publish(&frame_cam, frame_ents, n);
	return drew;
}

static void esp_work_fn(struct work_struct *w)
{
	int period = 1000 / (esp_fps < 5 ? 5 : (esp_fps > 60 ? 60 : esp_fps));

	if (READ_ONCE(want_on)) {
		mutex_lock(&esp_mtx);
		esp_draw_frame();
		mutex_unlock(&esp_mtx);
	} else {
		mutex_lock(&esp_mtx);
		esp_blank();
		mutex_unlock(&esp_mtx);
	}
	schedule_delayed_work(&esp_watch, msecs_to_jiffies(period));
}

/* ------------------------------------------------------------------ */
/* /proc 观察口（只读快照，不参与绘制）                                */
/* ------------------------------------------------------------------ */

static int esp_proc_show(struct seq_file *m, void *v)
{
	u32 i, n;

	(void)v;
	if (!esp_shm)
		return 0;
	n = esp_shm->count;
	seq_printf(m, "magic=0x%08x demo=%d fps=%d count=%u commits=%u\n",
		   esp_shm->magic, esp_demo, esp_fps, n, esp_shm->commits);
	seq_printf(m, "pid_base=0x%llx screen=%llux%llu canvas=%dx%d\n",
		   (unsigned long long)esp_shm->base,
		   (unsigned long long)esp_shm->screen[0],
		   (unsigned long long)esp_shm->screen[1], gw, gh);
	for (i = 0; i < n && i < 8; i++) {
		struct ed_ent *e = &esp_shm->ents[i];

		seq_printf(m, "[%u] %-8s team=%d hp=%d/%d bot=%d pos=%d,%d,%d\n",
			   i, e->name, e->team, (int)e->hp, (int)e->max_hp,
			   e->is_bot, (int)e->feet.x, (int)e->feet.y,
			   (int)e->feet.z);
	}
	return 0;
}

static int esp_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, esp_proc_show, NULL);
}

static const struct proc_ops esp_proc_fops = {
	.proc_open = esp_proc_open,
	.proc_read = seq_read,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

/* ------------------------------------------------------------------ */
/* 生命周期                                                            */
/* ------------------------------------------------------------------ */

int esp_init(void)
{
	esp_shm = vzalloc(sizeof(*esp_shm));
	if (esp_shm) {
		esp_shm->magic = ESP_SHM_MAGIC;
		proc_create("disp_aux_esp", 0444, NULL, &esp_proc_fops);
	}
	INIT_DELAYED_WORK(&esp_watch, esp_work_fn);
	schedule_delayed_work(&esp_watch, msecs_to_jiffies(200));
	LOG("esp init, demo=%d", esp_demo);
	return 0;
}

void esp_exit(void)
{
	cancel_delayed_work_sync(&esp_watch);
	mutex_lock(&esp_mtx);
	esp_blank();
	if (ebuf.fb && ebuf.mapped)
		drm_buf_unmap(&ebuf);
	vfree(ecanvas);
	ecanvas = NULL;
	remove_proc_entry("disp_aux_esp", NULL);
	vfree(esp_shm);
	esp_shm = NULL;
	mutex_unlock(&esp_mtx);
}