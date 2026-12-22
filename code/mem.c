// SPDX-License-Identifier: GPL-2.0
/*
 * mem.c - 读内存：定位目标进程的 libUE4.so，沿页表直接读共享的物理页
 *
 * 无痕读取：不 pin 页、不触发缺页、不改引用计数和页表标志，
 * 对目标进程的内存零改动，只做只读拷贝。
 */

#include "disp_aux.h"

bool mem_proc;                  /* 进程是否在线 */
bool mem_ok;                    /* .so 找到且 ELF 头可读 */
unsigned long mem_base;         /* libUE4.so 映射起始 */
unsigned long mem_end;          /* libUE4.so 映射结束 */
u64 mem_size;                   /* 映射总大小 */
DEFINE_MUTEX(mem_mtx);          /* 保护 mem_task，手动初始化与轮询互斥 */
struct delayed_work mem_watch;

static bool vma_is_so(struct vm_area_struct *vma, const char *so)
{
	struct file *f = vma->vm_file;
	const char *dn;

	if (!f || !f->f_path.dentry)
		return false;
	dn = f->f_path.dentry->d_name.name;
	return dn && !strcmp(dn, so);
}

/*
 * 无痕共享读取：
 *   不 pin、不缓存页引用。每次读取时沿目标 mm 的页表（follow_pte）拿到
 *   当前映射的物理页，再用内核线性映射（__va）直接读——和进程共享同一份
 *   物理页，数据实时；全程不触发缺页、不改引用计数、不碰页表标志位。
 */
static struct task_struct *mem_task;   /* 目标进程，持引用 */
static unsigned int mem_tick;

void mem_detach(void)
{
	if (mem_task) {
		put_task_struct(mem_task);
		mem_task = NULL;
	}
	mem_proc = false;
	mem_ok = false;
	mem_base = 0;
	mem_end = 0;
	mem_size = 0;
}

/* 只读直读：跨页自动拼接；页不在（未缺页进来）则失败，不去触发缺页 */
int mem_read(u64 va, void *buf, int len)
{
	struct mm_struct *mm;
	u8 *out = buf;
	int done = 0, ret = 0;

	if (!mem_task || len <= 0)
		return -1;
	mm = get_task_mm(mem_task);
	if (!mm)
		return -1;

	mmap_read_lock(mm);
	while (done < len) {
		unsigned long a = (unsigned long)va + done;
		unsigned int off = a & ~PAGE_MASK;
		int n = min_t(int, PAGE_SIZE - off, len - done);
		pte_t *ptep;
		spinlock_t *ptl;
		u8 *src;

		if (follow_pte(mm, a & PAGE_MASK, &ptep, &ptl)) {
			ret = -1;
			break;
		}
		/* 物理页 -> 内核线性映射，纯读拷贝，不碰页状态 */
		src = (u8 *)__va((phys_addr_t)pte_pfn(*ptep) << PAGE_SHIFT);
		memcpy(out + done, src + off, n);
		pte_unmap_unlock(ptep, ptl);
		done += n;
	}
	mmap_read_unlock(mm);
	mmput(mm);
	return ret;
}

/* 重新遍历目标进程的 VMA，返回 libUE4.so 的最低起止（找不到为 0） */
static void mem_find_so(unsigned long *lo, unsigned long *hi)
{
	struct mm_struct *mm = get_task_mm(mem_task);
	struct vm_area_struct *vma;
	unsigned long a = 0, b = 0;

	if (!mm)
		return;
	{
		VMA_ITERATOR(vmi, mm, 0);

		mmap_read_lock(mm);
		for_each_vma(vmi, vma) {
			if (!vma_is_so(vma, TARGET_SO))
				continue;
			if (!a || vma->vm_start < a)
				a = vma->vm_start;
			if (vma->vm_end > b)
				b = vma->vm_end;
		}
		mmap_read_unlock(mm);
	}
	mmput(mm);
	*lo = a;
	*hi = b;
}

/* 首次连接：找进程 + 找 .so + pin 起始页校验 ELF 头 */
void mem_attach(void)
{
	struct task_struct *p, *t = NULL;
	unsigned long lo = 0, hi = 0;
	u8 hdr[4];

	rcu_read_lock();
	for_each_process(p) {
		if (strcmp(p->comm, TARGET_COMM))
			continue;
		t = get_task_struct(p);
		break;
	}
	rcu_read_unlock();
	if (!t)
		return;

	mem_task = t;
	mem_find_so(&lo, &hi);
	if (!lo || hi <= lo) {
		put_task_struct(t);
		mem_task = NULL;
		return;
	}
	mem_proc = true;
	mem_base = lo;
	mem_end = hi;
	mem_size = (u64)(hi - lo);
	if (mem_read(lo, hdr, 4) == 0 && hdr[0] == 0x7f && hdr[1] == 'E' &&
	    hdr[2] == 'L' && hdr[3] == 'F')
		mem_ok = true;
}

/* 高频轮询（16ms）：负责连接/掉线检测；映射变化每 16 拍复核一次 */
static void mem_poll(void)
{
	unsigned long lo, hi;

	if (!mem_task) {
		mem_attach();
		return;
	}
	/* 进程退出时 task->mm 会被清空 */
	if (!READ_ONCE(mem_task->mm)) {
		mem_detach();
		return;
	}
	if (++mem_tick % 16)
		return;
	mem_find_so(&lo, &hi);
	if (lo != mem_base || hi != mem_end) {
		/* .so 被卸载或重定位：拆掉重连 */
		mem_detach();
		mem_attach();
	}
}

void mem_work_fn(struct work_struct *w)
{
	bool p0 = mem_proc, o0 = mem_ok;
	unsigned long b0 = mem_base, e0 = mem_end;

	mutex_lock(&mem_mtx);
	mem_poll();
	mutex_unlock(&mem_mtx);
	if (p0 != mem_proc || o0 != mem_ok || b0 != mem_base ||
	    e0 != mem_end) {
		mutex_lock(&ui_mtx);
		if (ui_on && !ui_blank)
			paint_locked();
		mutex_unlock(&ui_mtx);
	}
	schedule_delayed_work(&mem_watch, msecs_to_jiffies(16));
}
