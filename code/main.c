// SPDX-License-Identifier: GPL-2.0
/*
 * main.c - 模块入口：初始化各子系统、启动定时任务、卸载收尾
 */

#include "disp_aux.h"

static struct delayed_work boot_work;
static int boot_tries;

static void boot_fn(struct work_struct *w)
{
	int ret = show_ui();

	if (!ret) {
		LOG("ui shown");
		return;
	}
	boot_tries++;
	ERR("auto show failed (%d), try %d", ret, boot_tries);
	if (boot_tries < 20)
		schedule_delayed_work(&boot_work, msecs_to_jiffies(500));
}

static int __init disp_aux_init(void)
{
	input_init();
	/*
	 * /dev/dri/card0 必须在进程上下文（加载模块的 ksud 进程）里打开：
	 * kworker 属于内核线程，SELinux 不允许它访问 /dev/dri 下的设备，
	 * 会返回 EACCES，表现为后续自动显示全部失败。
	 * 先在这里打开好，工作队列只做 dumb buffer / 原子提交，不再碰路径。
	 */
	if (open_card())
		ERR("open card in init failed");
	esp_init();
	INIT_DELAYED_WORK(&boot_work, boot_fn);
	INIT_DELAYED_WORK(&ui_watch, watch_work);
	INIT_DELAYED_WORK(&mem_watch, mem_work_fn);
	schedule_delayed_work(&boot_work, msecs_to_jiffies(100));
	schedule_delayed_work(&ui_watch, msecs_to_jiffies(300));
	schedule_delayed_work(&mem_watch, msecs_to_jiffies(16));
	LOG("loaded v1.7 (auto show, center, rotate, esp plane)");
	return 0;
}

static void __exit disp_aux_exit(void)
{
	input_exit();
	esp_exit();
	cancel_delayed_work_sync(&ui_watch);
	cancel_delayed_work_sync(&mem_watch);
	mem_detach();
	cancel_delayed_work_sync(&boot_work);
	drm_cleanup();
}

module_init(disp_aux_init);
module_exit(disp_aux_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Display auxiliary driver");
MODULE_VERSION("1.0");
