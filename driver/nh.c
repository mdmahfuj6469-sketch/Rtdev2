// SPDX-License-Identifier: GPL-2.0
/*
 * nh - memory access driver (arm64, Linux 4.14)
 *
 * Userspace ABI is the same as the working 4.14.186 reference module, so
 * the existing client header (kernel.h) works unchanged:
 *
 *   0x800 OP_INIT_KEY      char *           accepts any key -> 0
 *   0x801 OP_READ_MEM      COPY_MEMORY *    { pid, addr, buffer, size }  32 bytes
 *   0x802 OP_WRITE_MEM     COPY_MEMORY *
 *   0x803 OP_MODULE_BASE   MODULE_BASE *    { pid, name, base }          24 bytes in/out
 *   0x804 HWBP_ADD         HW_BP_INFO *     register (360 bytes, see below)
 *   0x805 HWBP_GET_HITS    HWBP_HIT_ARGS *  consume hits, fill out_buf
 *   0x806 HWBP_ENABLE      HW_BP_INFO *     update config + (re)arm
 *   0x807 HWBP_CLEAR       NULL             unregister every breakpoint
 *   0x809 HWBP_DISABLE     HW_BP_INFO *     unregister pid/addr
 *   0x810 HIDE_PROCESS     NULL             bookkeeping only (see note)
 *   0x811 RECOVER_PROCESS  NULL             bookkeeping only (see note)
 *
 * HWBP goes through the kernel's own user hw_breakpoint API
 * (register_user_hw_breakpoint / unregister_hw_breakpoint) - no hooks,
 * no kprobes.  struct HW_BP_INFO / REGS_INFO / HWBP_HIT_ITEM /
 * HWBP_HIT_ARGS are byte-for-byte the ones in the client header.
 *
 * Read / write go through access_process_vm() (same path as /proc/pid/mem),
 * page by page, with FOLL_FORCE so read-only mappings can be written too.
 *
 * ---------------------------------------------------------------------------
 * DOUBLE-LOAD SAFETY  --  what was wrong with the reference module
 * ---------------------------------------------------------------------------
 * The reference init failure path (device_create() failing) did
 *
 *      list_del_rcu(&THIS_MODULE->list);   // unlink itself
 *      kobject_del(&THIS_MODULE->mkobj.kobj);
 *      return -ERR;                        // init failed
 *
 * and then the kernel's do_init_module() -> free_module() ran on a module
 * that had already unlinked itself. That leaves the module list bookkeeping
 * inconsistent, which is exactly the kind of corruption that shows up later
 * as "the phone will not reboot". It also called remove_proc_entry() twice
 * for entries that were never created.
 *
 * This version:
 *   1. never unlinks itself from the module list and never deletes its own
 *      kobject -> /proc/modules, rmmod, insmod and reboot stay consistent;
 *   2. enforces a single instance with the fixed class name "nhdrv":
 *      a second insert fails cleanly in class_create() with -EEXIST and
 *      unwinds everything it allocated (no half-registered device left);
 *   3. unwinds exactly what it created on every error path;
 *   4. keeps the module listed in /proc/modules on purpose, so it can
 *      always be unloaded/reloaded with rmmod/insmod.
 */

#include <linux/version.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/uaccess.h>
#include <linux/sched.h>
#include <linux/sched/mm.h>
#include <linux/sched/task.h>
#include <linux/mm.h>
#include <linux/mm_types.h>
#include <linux/pid.h>
#include <linux/slab.h>
#include <linux/random.h>
#include <linux/string.h>
#include <linux/err.h>
#include <linux/ktime.h>
#include <linux/perf_event.h>
#include <linux/hw_breakpoint.h>
#ifdef CONFIG_COMPAT
#include <linux/compat.h>
#endif

/* ------------------------------------------------------------------ */
/* ABI                                                                */
/* ------------------------------------------------------------------ */
#define NH_IOCTL_INIT_KEY        0x800
#define NH_IOCTL_READ_MEM        0x801
#define NH_IOCTL_WRITE_MEM       0x802
#define NH_IOCTL_MODULE_BASE     0x803
#define NH_IOCTL_HWBP_ADD        0x804
#define NH_IOCTL_HWBP_GET_HITS   0x805
#define NH_IOCTL_HWBP_ENABLE     0x806
#define NH_IOCTL_HWBP_CLEAR      0x807
#define NH_IOCTL_HWBP_DISABLE    0x809
#define NH_IOCTL_HIDE_PROCESS    0x810
#define NH_IOCTL_RECOVER_PROCESS 0x811

#define NH_XFER_MAX   (32u * 1024u * 1024u)
#define NH_NAME_LEN   6

struct nh_copy_memory {
	pid_t pid;
	unsigned long addr;
	void __user *buffer;
	size_t size;
};

struct nh_module_base {
	pid_t pid;
	char __user *name;
	unsigned long base;
};

struct nh_hwbp_hit_args {
	pid_t pid;
	unsigned long addr;
	void __user *out_buf;
	int out_len;
	int real_count;
};

/*
 * HWBP ABI - byte-for-byte identical to the client header (kernel.h):
 *
 *   struct HW_BP_INFO   : pid, addr, type, len, <gp reg modify set>,
 *                         <fp reg modify set>                       360 bytes
 *   struct REGS_INFO    : regs[31], sp, pc, pstate                272 bytes
 *   struct HWBP_HIT_ITEM: task_id, hit_addr, hit_time, REGS_INFO  296 bytes
 *   struct HWBP_HIT_ARGS: pid, addr, out_buf, out_len, real_count  32 bytes
 *
 * type : 1 = R, 2 = W, 3 = RW, 4 = X   (HW_BP_TYPE_* in the header)
 */
#define NH_MODREGS 10

struct nh_regs_info {
	u64 regs[31];
	u64 sp;
	u64 pc;
	u64 pstate;
};

struct nh_hit_item {
	s32 task_id;
	s32 __pad;
	u64 hit_addr;
	u64 hit_time;
	struct nh_regs_info regs_info;
};

struct nh_hwbp_info {
	s32 pid;
	s32 __pad0;
	u64 addr;
	s32 type;
	s32 len;
	u8 is_write_gp_regs;
	u8 __pad1[3];
	s32 gp_reg_count;
	s32 gp_reg_indices[NH_MODREGS];
	u64 gp_reg_values[NH_MODREGS];
	u8 is_write_fp_regs;
	u8 __pad2[3];
	s32 fp_reg_count;
	s32 fp_reg_indices[NH_MODREGS];
	u64 fp_reg_values[NH_MODREGS][2];
};

#ifdef CONFIG_COMPAT
struct nh_copy_memory32 {
	s32 pid;
	u32 addr;
	u32 buffer;
	u32 size;
};

struct nh_module_base32 {
	s32 pid;
	u32 name;
	u32 base;
	u16 index;
	u16 pad;
};

struct nh_hwbp_hit_args32 {
	s32 pid;
	u32 addr;
	u32 out_buf;
	s32 out_len;
	s32 real_count;
};

/* 32-bit (AArch32 / AAPCS) layouts: uintptr_t and pointers are 4 bytes. */
struct nh_hwbp_info32 {
	s32 pid;
	u32 addr;
	s32 type;
	s32 len;
	u8 is_write_gp_regs;
	u8 __pad1[3];
	s32 gp_reg_count;
	s32 gp_reg_indices[NH_MODREGS];
	u64 gp_reg_values[NH_MODREGS];
	u8 is_write_fp_regs;
	u8 __pad2[3];
	s32 fp_reg_count;
	s32 fp_reg_indices[NH_MODREGS];
	u64 fp_reg_values[NH_MODREGS][2];
};

struct nh_hit_item32 {
	s32 task_id;
	u32 hit_addr;
	u64 hit_time;
	struct nh_regs_info regs_info;
};
#endif

/* ------------------------------------------------------------------ */
/* Device state                                                       */
/* ------------------------------------------------------------------ */
static char nh_devname[NH_NAME_LEN + 1];
static dev_t nh_devt;
static struct cdev nh_cdev;
static struct class *nh_class;
static struct device *nh_device;

/* ------------------------------------------------------------------ */
/* Memory read / write                                                */
/* ------------------------------------------------------------------ */
static long nh_mem_rw(pid_t pid, unsigned long addr, void __user *ubuf,
		      size_t size, bool write)
{
	struct task_struct *task;
	struct pid *pidp;
	void *kbuf;
	size_t done = 0, chunk;
	long ret = 0;
	int n;

	if (!ubuf || !size || size > NH_XFER_MAX || !addr)
		return -EINVAL;
	if (pid <= 0)
		return -ESRCH;

	pidp = find_get_pid(pid);
	if (!pidp)
		return -ESRCH;
	task = get_pid_task(pidp, PIDTYPE_PID);
	put_pid(pidp);
	if (!task)
		return -ESRCH;

	kbuf = kmalloc(PAGE_SIZE, GFP_KERNEL);
	if (!kbuf) {
		ret = -ENOMEM;
		goto out_task;
	}

	while (done < size) {
		chunk = PAGE_SIZE - (size_t)(addr & (PAGE_SIZE - 1));
		if (chunk > size - done)
			chunk = size - done;

		if (write) {
			if (copy_from_user(kbuf, (char __user *)ubuf + done,
					   chunk)) {
				ret = -EFAULT;
				break;
			}
			n = access_process_vm(task, addr, kbuf, (int)chunk,
					      FOLL_FORCE | FOLL_WRITE);
		} else {
			n = access_process_vm(task, addr, kbuf, (int)chunk,
					      FOLL_FORCE);
			if (n > 0 &&
			    copy_to_user((char __user *)ubuf + done, kbuf,
					 (unsigned long)n)) {
				ret = -EFAULT;
				break;
			}
		}

		if (n <= 0) {
			ret = -EFAULT;
			break;
		}
		done += (size_t)n;
		addr += (unsigned long)n;
	}

	kfree(kbuf);

out_task:
	put_task_struct(task);
	return ret;
}

/* ------------------------------------------------------------------ */
/* Module base lookup inside the target's VMA list                    */
/* ------------------------------------------------------------------ */
static long nh_find_base(pid_t pid, const char __user *uname,
			 unsigned long *out)
{
	struct task_struct *task;
	struct pid *pidp;
	struct mm_struct *mm;
	struct vm_area_struct *vma;
	char *kname;
	long ret = -ENOENT;

	if (pid <= 0 || !uname)
		return -EINVAL;

	kname = kmalloc(256, GFP_KERNEL);
	if (!kname)
		return -ENOMEM;

	if (strncpy_from_user(kname, uname, 255) < 0) {
		kfree(kname);
		return -EFAULT;
	}
	kname[255] = '\0';

	pidp = find_get_pid(pid);
	if (!pidp) {
		kfree(kname);
		return -ESRCH;
	}
	task = get_pid_task(pidp, PIDTYPE_PID);
	put_pid(pidp);
	if (!task) {
		kfree(kname);
		return -ESRCH;
	}

	mm = get_task_mm(task);
	if (!mm) {
		put_task_struct(task);
		kfree(kname);
		return -ESRCH;
	}

	down_read(&mm->mmap_sem);
	for (vma = mm->mmap; vma; vma = vma->vm_next) {
		struct file *f = vma->vm_file;
		const char *bn;

		if (!f || !f->f_path.dentry)
			continue;
		bn = f->f_path.dentry->d_name.name;
		if (bn && strcmp(bn, kname) == 0) {
			*out = vma->vm_start;
			ret = 0;
			break;
		}
	}
	up_read(&mm->mmap_sem);

	mmput(mm);
	put_task_struct(task);
	kfree(kname);
	return ret;
}

/* ------------------------------------------------------------------ */
/* hide / recover process (0x810 / 0x811)                             */
/* ------------------------------------------------------------------ */
#define NH_HIDDEN_MAX 16
static pid_t nh_hidden_pids[NH_HIDDEN_MAX];
static int nh_hidden_count;
static DEFINE_SPINLOCK(nh_hidden_lock);

/*
 * The client header calls hide_process()/recover_process() without any
 * argument, so the target is always the calling thread group.
 *
 * With hooks forbidden (no syscall patching, no kprobes, no inline hooks)
 * there is no safe way to rip a task out of the pid namespace: unlinking
 * list_head entries in task_struct/struct pid is exactly the kind of list
 * surgery that leaves the kernel inconsistent and is what breaks reboot.
 * So this keeps a bookkeeping list and returns success.  Read/write,
 * module-base and HWBP are unaffected.
 */
static long nh_hide_process(bool hide)
{
	pid_t tgid = task_tgid_nr(current);
	unsigned long flags;
	int i;

	spin_lock_irqsave(&nh_hidden_lock, flags);
	if (hide) {
		for (i = 0; i < nh_hidden_count; i++) {
			if (nh_hidden_pids[i] == tgid) {
				spin_unlock_irqrestore(&nh_hidden_lock, flags);
				return 0;
			}
		}
		if (nh_hidden_count < NH_HIDDEN_MAX)
			nh_hidden_pids[nh_hidden_count++] = tgid;
	} else {
		for (i = 0; i < nh_hidden_count; i++) {
			if (nh_hidden_pids[i] == tgid) {
				nh_hidden_pids[i] =
					nh_hidden_pids[--nh_hidden_count];
				break;
			}
		}
	}
	spin_unlock_irqrestore(&nh_hidden_lock, flags);
	return 0;
}

/* ------------------------------------------------------------------ */
/* Hardware breakpoints (0x804..0x809)                                */
/*                                                                    */
/* Uses the kernel's own user hw_breakpoint API (perf events):        */
/*   register_user_hw_breakpoint() / unregister_hw_breakpoint()       */
/* No inline hooks, no kprobes, no syscall patching.                  */
/*                                                                    */
/*   type 1 = R, 2 = W, 3 = RW, 4 = X                                 */
/*   on a hit the handler                                     */
/*     - records task id, addr, monotonic ms and a full pt_regs copy  */
/*       (regs[0..30], sp, pc, pstate) into the per-bp hit queue      */
/*     - applies the gp-register edits from the HW_BP_INFO            */
/*       (index 0..30 = x0..x30, 31 = sp, 32 = pc, 33 = pstate)       */
/*     - applies the fp-register edits (index 0..31 = v0..v31)        */
/*                                                                    */
/* 0x805 GET_HITS consumes the queue (oldest first) and copies        */
/* HWBP_HIT_ITEM records into out_buf (up to out_len / sizeof(item)), */
/* sets real_count to the number copied.  pid / addr in HWBP_HIT_ARGS */
/* act as optional filters (0 = any).                                 */
/* ------------------------------------------------------------------ */
#if IS_ENABLED(CONFIG_HAVE_HW_BREAKPOINT) && IS_ENABLED(CONFIG_PERF_EVENTS)
#define NH_HWBP 1
#else
#define NH_HWBP 0
#endif

#define NH_HWBP_MAX 8
#define NH_HIT_RING 64
#define NH_HITS_COPY_MAX 256

#if NH_HWBP

struct nh_bp {
	struct perf_event *event;
	struct nh_hwbp_info cfg;
	spinlock_t lock;
	struct nh_hit_item *hits;
	u32 hit_head;
	u32 hit_tail;
	u32 hit_count;
};

static struct nh_bp *nh_bps[NH_HWBP_MAX];
static DEFINE_MUTEX(nh_bp_mutex);

static void nh_hwbp_handler(struct perf_event *event,
			    struct perf_sample_data *data,
			    struct pt_regs *regs)
{
	struct nh_bp *bp = event->overflow_handler_context;
	struct nh_hit_item *it;
	unsigned long flags;
	int i;

	if (!bp || !regs)
		return;

	spin_lock_irqsave(&bp->lock, flags);

	if (bp->hit_count == NH_HIT_RING) {
		bp->hit_tail = (bp->hit_tail + 1) % NH_HIT_RING;
		bp->hit_count--;
	}
	it = &bp->hits[bp->hit_head];
	it->task_id = current->pid;
	it->__pad = 0;
	it->hit_addr = bp->cfg.addr;
	it->hit_time = ktime_get_ns() / 1000000ULL;
	for (i = 0; i < 31; i++)
		it->regs_info.regs[i] = regs->regs[i];
	it->regs_info.sp = regs->sp;
	it->regs_info.pc = regs->pc;
	it->regs_info.pstate = regs->pstate;
	bp->hit_head = (bp->hit_head + 1) % NH_HIT_RING;
	bp->hit_count++;

	spin_unlock_irqrestore(&bp->lock, flags);

	/* gp register edits take effect on the return to userspace */
	if (bp->cfg.is_write_gp_regs) {
		for (i = 0; i < bp->cfg.gp_reg_count && i < NH_MODREGS; i++) {
			s32 idx = bp->cfg.gp_reg_indices[i];
			u64 v = bp->cfg.gp_reg_values[i];

			if (idx >= 0 && idx < 31)
				regs->regs[idx] = v;
			else if (idx == 31)
				regs->sp = v;
			else if (idx == 32)
				regs->pc = v;
			else if (idx == 33)
				regs->pstate = v;
		}
	}

#if defined(CONFIG_ARM64)
	/*
	 * fp registers are not part of pt_regs; they live in the task's
	 * fpsimd state.  Write it and flag the state as "memory is
	 * authoritative" so the return-to-user path reloads it.
	 */
	if (bp->cfg.is_write_fp_regs) {
		struct user_fpsimd_state *uf;

		/*
		 * 4.14 arm64:
		 *   thread_struct.uw.fpsimd_state.user_fpsimd   (struct fpsimd_state)
		 * 4.17+ replaced struct fpsimd_state with the plain
		 * user_fpsimd_state.
		 */
#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 17, 0)
		uf = &current->thread.uw.fpsimd_state.user_fpsimd;
#else
		uf = &current->thread.uw.fpsimd_state;
#endif
		for (i = 0; i < bp->cfg.fp_reg_count && i < NH_MODREGS; i++) {
			s32 idx = bp->cfg.fp_reg_indices[i];

			if (idx >= 0 && idx < 32) {
				uf->vregs[idx] =
					((__uint128_t)bp->cfg.fp_reg_values[i][1] << 64) |
					(__uint128_t)bp->cfg.fp_reg_values[i][0];
				set_thread_flag(TIF_FOREIGN_FPSTATE);
			}
		}
	}
#endif
}

static int nh_hwbp_arm(struct nh_bp *bp)
{
	struct perf_event_attr attr;
	struct perf_event *ev;
	struct task_struct *task;
	struct pid *pidp;
	int bp_type;

	switch (bp->cfg.type) {
	case 1:
		bp_type = HW_BREAKPOINT_R;
		break;
	case 2:
		bp_type = HW_BREAKPOINT_W;
		break;
	case 3:
		bp_type = HW_BREAKPOINT_RW;
		break;
	case 4:
		bp_type = HW_BREAKPOINT_X;
		break;
	default:
		return -EINVAL;
	}

	memset(&attr, 0, sizeof(attr));
	attr.type = PERF_TYPE_BREAKPOINT;
	attr.size = sizeof(attr);
	attr.bp_type = bp_type;
	attr.bp_addr = bp->cfg.addr;
	if (bp_type == HW_BREAKPOINT_X)
		attr.bp_len = HW_BREAKPOINT_LEN_4;
	else if (bp->cfg.len == 1 || bp->cfg.len == 2 ||
		 bp->cfg.len == 4 || bp->cfg.len == 8)
		attr.bp_len = bp->cfg.len;
	else
		attr.bp_len = HW_BREAKPOINT_LEN_4;
	attr.sample_period = 1;
	attr.exclude_kernel = 1;
	attr.exclude_hv = 1;
	attr.disabled = 0;

	pidp = find_get_pid(bp->cfg.pid);
	if (!pidp)
		return -ESRCH;
	task = get_pid_task(pidp, PIDTYPE_PID);
	put_pid(pidp);
	if (!task)
		return -ESRCH;

	ev = register_user_hw_breakpoint(&attr, nh_hwbp_handler, bp, task);
	put_task_struct(task);

	if (IS_ERR(ev))
		return PTR_ERR(ev);

	bp->event = ev;
	return 0;
}

static struct nh_bp *nh_bp_find_locked(pid_t pid, u64 addr)
{
	int i;

	for (i = 0; i < NH_HWBP_MAX; i++) {
		if (nh_bps[i] && nh_bps[i]->cfg.pid == pid &&
		    (addr == 0 || nh_bps[i]->cfg.addr == addr))
			return nh_bps[i];
	}
	return NULL;
}

static void nh_bp_free_locked(struct nh_bp *bp)
{
	int i;

	for (i = 0; i < NH_HWBP_MAX; i++) {
		if (nh_bps[i] == bp) {
			nh_bps[i] = NULL;
			break;
		}
	}
	if (bp->event) {
		unregister_hw_breakpoint(bp->event);
		bp->event = NULL;
	}
	kfree(bp->hits);
	kfree(bp);
}

/* used by both 0x804 ADD and 0x806 ENABLE: register or re-arm */
static long nh_hwbp_set(const struct nh_hwbp_info *info)
{
	struct nh_bp *bp;
	int i, slot = -1, ret;
	bool created = false;

	if (info->pid <= 0 || !info->addr)
		return -EINVAL;
	if (info->type < 1 || info->type > 4)
		return -EINVAL;

	mutex_lock(&nh_bp_mutex);

	bp = nh_bp_find_locked(info->pid, info->addr);
	if (!bp) {
		for (i = 0; i < NH_HWBP_MAX; i++) {
			if (!nh_bps[i]) {
				slot = i;
				break;
			}
		}
		if (slot < 0) {
			ret = -ENOSPC;
			goto out;
		}
		bp = kzalloc(sizeof(*bp), GFP_KERNEL);
		if (!bp) {
			ret = -ENOMEM;
			goto out;
		}
		bp->hits = kcalloc(NH_HIT_RING, sizeof(struct nh_hit_item),
				   GFP_KERNEL);
		if (!bp->hits) {
			kfree(bp);
			ret = -ENOMEM;
			goto out;
		}
		spin_lock_init(&bp->lock);
		nh_bps[slot] = bp;
		created = true;
	}

	if (bp->event) {
		unregister_hw_breakpoint(bp->event);
		bp->event = NULL;
	}
	bp->cfg = *info;
	bp->cfg.gp_reg_count = clamp_t(s32, info->gp_reg_count, 0, NH_MODREGS);
	bp->cfg.fp_reg_count = clamp_t(s32, info->fp_reg_count, 0, NH_MODREGS);

	ret = nh_hwbp_arm(bp);
	if (ret && created)
		nh_bp_free_locked(bp);

out:
	mutex_unlock(&nh_bp_mutex);
	return ret;
}

static long nh_hwbp_disable(const struct nh_hwbp_info *info)
{
	struct nh_bp *bp;

	if (info->pid <= 0)
		return -EINVAL;

	mutex_lock(&nh_bp_mutex);
	bp = nh_bp_find_locked(info->pid, info->addr);
	if (bp && bp->event) {
		unregister_hw_breakpoint(bp->event);
		bp->event = NULL;
	}
	mutex_unlock(&nh_bp_mutex);
	return 0;
}

static long nh_hwbp_clear_all(void)
{
	int i;

	mutex_lock(&nh_bp_mutex);
	for (i = 0; i < NH_HWBP_MAX; i++) {
		if (nh_bps[i])
			nh_bp_free_locked(nh_bps[i]);
	}
	mutex_unlock(&nh_bp_mutex);
	return 0;
}

static int nh_hwbp_collect(pid_t fpid, u64 faddr,
			   struct nh_hit_item *dst, int max)
{
	int i, n = 0;

	mutex_lock(&nh_bp_mutex);
	for (i = 0; i < NH_HWBP_MAX && n < max; i++) {
		struct nh_bp *bp = nh_bps[i];
		unsigned long flags;

		if (!bp)
			continue;
		if (fpid > 0 && bp->cfg.pid != fpid)
			continue;
		if (faddr && bp->cfg.addr != faddr)
			continue;

		spin_lock_irqsave(&bp->lock, flags);
		while (bp->hit_count && n < max) {
			dst[n++] = bp->hits[bp->hit_tail];
			bp->hit_tail = (bp->hit_tail + 1) % NH_HIT_RING;
			bp->hit_count--;
		}
		spin_unlock_irqrestore(&bp->lock, flags);
	}
	mutex_unlock(&nh_bp_mutex);
	return n;
}

#else  /* !NH_HWBP : kernel has no hw_breakpoint support -> stubs */

static long nh_hwbp_set(const struct nh_hwbp_info *info)
{
	return 0;
}

static long nh_hwbp_disable(const struct nh_hwbp_info *info)
{
	return 0;
}

static long nh_hwbp_clear_all(void)
{
	return 0;
}

static int nh_hwbp_collect(pid_t fpid, u64 faddr,
			   struct nh_hit_item *dst, int max)
{
	return 0;
}

#endif /* NH_HWBP */

static long nh_hwbp_get_hits64(void __user *uarg)
{
	struct nh_hwbp_hit_args ha;
	struct nh_hit_item *items;
	int cap, n;

	if (copy_from_user(&ha, uarg, sizeof(ha)))
		return -EFAULT;
	if (!ha.out_buf || ha.out_len <= 0)
		return -EINVAL;

	cap = ha.out_len / (int)sizeof(struct nh_hit_item);
	if (cap <= 0)
		return -EINVAL;
	if (cap > NH_HITS_COPY_MAX)
		cap = NH_HITS_COPY_MAX;

	items = kmalloc(sizeof(*items) * cap, GFP_KERNEL);
	if (!items)
		return -ENOMEM;

	n = nh_hwbp_collect(ha.pid, ha.addr, items, cap);
	if (n > 0 && copy_to_user(ha.out_buf, items,
				  (unsigned long)n * sizeof(*items))) {
		kfree(items);
		return -EFAULT;
	}
	kfree(items);

	ha.real_count = n;
	if (copy_to_user(uarg, &ha, sizeof(ha)))
		return -EFAULT;
	return 0;
}

#ifdef CONFIG_COMPAT
static long nh_hwbp_get_hits32(void __user *uarg)
{
	struct nh_hwbp_hit_args32 ha32;
	struct nh_hit_item *items = NULL;
	struct nh_hit_item32 *items32 = NULL;
	int cap, n = 0, i;

	if (copy_from_user(&ha32, uarg, sizeof(ha32)))
		return -EFAULT;
	if (!ha32.out_buf || ha32.out_len <= 0)
		return -EINVAL;

	cap = ha32.out_len / (int)sizeof(struct nh_hit_item32);
	if (cap <= 0)
		return -EINVAL;
	if (cap > NH_HITS_COPY_MAX)
		cap = NH_HITS_COPY_MAX;

	items = kmalloc(sizeof(*items) * cap, GFP_KERNEL);
	items32 = kmalloc(sizeof(*items32) * cap, GFP_KERNEL);
	if (!items || !items32) {
		kfree(items);
		kfree(items32);
		return -ENOMEM;
	}

	n = nh_hwbp_collect(ha32.pid, (u64)ha32.addr, items, cap);
	for (i = 0; i < n; i++) {
		items32[i].task_id = items[i].task_id;
		items32[i].hit_addr = (u32)items[i].hit_addr;
		items32[i].hit_time = items[i].hit_time;
		items32[i].regs_info = items[i].regs_info;
	}
	kfree(items);

	if (n > 0 && copy_to_user((void __user *)(unsigned long)ha32.out_buf,
				  items32,
				  (unsigned long)n * sizeof(*items32))) {
		kfree(items32);
		return -EFAULT;
	}
	kfree(items32);

	ha32.real_count = n;
	if (copy_to_user(uarg, &ha32, sizeof(ha32)))
		return -EFAULT;
	return 0;
}

static void nh_hwbp_info_from32(struct nh_hwbp_info *dst,
				const struct nh_hwbp_info32 *src)
{
	memset(dst, 0, sizeof(*dst));
	dst->pid = src->pid;
	dst->addr = (u64)src->addr;
	dst->type = src->type;
	dst->len = src->len;
	dst->is_write_gp_regs = src->is_write_gp_regs;
	dst->gp_reg_count = src->gp_reg_count;
	memcpy(dst->gp_reg_indices, src->gp_reg_indices,
	       sizeof(dst->gp_reg_indices));
	memcpy(dst->gp_reg_values, src->gp_reg_values,
	       sizeof(dst->gp_reg_values));
	dst->is_write_fp_regs = src->is_write_fp_regs;
	dst->fp_reg_count = src->fp_reg_count;
	memcpy(dst->fp_reg_indices, src->fp_reg_indices,
	       sizeof(dst->fp_reg_indices));
	memcpy(dst->fp_reg_values, src->fp_reg_values,
	       sizeof(dst->fp_reg_values));
}
#endif /* CONFIG_COMPAT */

/* ------------------------------------------------------------------ */
/* ioctl - native 64-bit                                              */
/* ------------------------------------------------------------------ */
static long nh_ioctl64(unsigned int cmd, unsigned long arg)
{
	struct nh_copy_memory cm;
	struct nh_module_base mb;
	struct nh_hwbp_info hi;
	char key[8];

	switch (cmd) {
	case NH_IOCTL_INIT_KEY:
		if (!arg)
			return -EINVAL;
		if (copy_from_user(key, (void __user *)arg, 1))
			return -EFAULT;
		return 0;

	case NH_IOCTL_READ_MEM:
	case NH_IOCTL_WRITE_MEM:
		if (!arg)
			return -EINVAL;
		if (copy_from_user(&cm, (void __user *)arg, sizeof(cm)))
			return -EFAULT;
		return nh_mem_rw(cm.pid, cm.addr, cm.buffer, cm.size,
				 cmd == NH_IOCTL_WRITE_MEM);

	case NH_IOCTL_MODULE_BASE:
		if (!arg)
			return -EINVAL;
		if (copy_from_user(&mb, (void __user *)arg, sizeof(mb)))
			return -EFAULT;
		if (nh_find_base(mb.pid, mb.name, &mb.base))
			return -ENOENT;
		if (copy_to_user((void __user *)arg, &mb, sizeof(mb)))
			return -EFAULT;
		return 0;

	case NH_IOCTL_HWBP_GET_HITS:
		if (!arg)
			return -EINVAL;
		return nh_hwbp_get_hits64((void __user *)arg);

	case NH_IOCTL_HWBP_ADD:
	case NH_IOCTL_HWBP_ENABLE:
		if (!arg)
			return -EINVAL;
		if (copy_from_user(&hi, (void __user *)arg, sizeof(hi)))
			return -EFAULT;
		return nh_hwbp_set(&hi);

	case NH_IOCTL_HWBP_DISABLE:
		if (!arg)
			return 0;
		if (copy_from_user(&hi, (void __user *)arg, sizeof(hi)))
			return -EFAULT;
		return nh_hwbp_disable(&hi);

	case NH_IOCTL_HWBP_CLEAR:
		return nh_hwbp_clear_all();

	case NH_IOCTL_HIDE_PROCESS:
		return nh_hide_process(true);

	case NH_IOCTL_RECOVER_PROCESS:
		return nh_hide_process(false);

	default:
		return -ENOTTY;
	}
}

/* ------------------------------------------------------------------ */
/* ioctl - 32-bit compat                                              */
/* ------------------------------------------------------------------ */
#ifdef CONFIG_COMPAT
static long nh_ioctl32(unsigned int cmd, unsigned long arg)
{
	struct nh_copy_memory32 cm32;
	struct nh_module_base32 mb32;
	struct nh_hwbp_info32 hi32;
	struct nh_hwbp_info hi;
	unsigned long base = 0;

	switch (cmd) {
	case NH_IOCTL_INIT_KEY:
		return nh_ioctl64(cmd, arg);

	case NH_IOCTL_READ_MEM:
	case NH_IOCTL_WRITE_MEM:
		if (!arg)
			return -EINVAL;
		if (copy_from_user(&cm32, (void __user *)arg, sizeof(cm32)))
			return -EFAULT;
		return nh_mem_rw(cm32.pid, (unsigned long)cm32.addr,
				 (void __user *)(unsigned long)cm32.buffer,
				 (size_t)cm32.size,
				 cmd == NH_IOCTL_WRITE_MEM);

	case NH_IOCTL_MODULE_BASE:
		if (!arg)
			return -EINVAL;
		if (copy_from_user(&mb32, (void __user *)arg, sizeof(mb32)))
			return -EFAULT;
		if (nh_find_base(mb32.pid,
				 (const char __user *)(unsigned long)mb32.name,
				 &base))
			return -ENOENT;
		mb32.base = (u32)base;
		if (copy_to_user((void __user *)arg, &mb32, sizeof(mb32)))
			return -EFAULT;
		return 0;

	case NH_IOCTL_HWBP_GET_HITS:
		if (!arg)
			return -EINVAL;
		return nh_hwbp_get_hits32((void __user *)arg);

	case NH_IOCTL_HWBP_ADD:
	case NH_IOCTL_HWBP_ENABLE:
		if (!arg)
			return -EINVAL;
		if (copy_from_user(&hi32, (void __user *)arg, sizeof(hi32)))
			return -EFAULT;
		nh_hwbp_info_from32(&hi, &hi32);
		return nh_hwbp_set(&hi);

	case NH_IOCTL_HWBP_DISABLE:
		if (!arg)
			return 0;
		if (copy_from_user(&hi32, (void __user *)arg, sizeof(hi32)))
			return -EFAULT;
		nh_hwbp_info_from32(&hi, &hi32);
		return nh_hwbp_disable(&hi);

	case NH_IOCTL_HWBP_CLEAR:
		return nh_hwbp_clear_all();

	case NH_IOCTL_HIDE_PROCESS:
		return nh_hide_process(true);

	case NH_IOCTL_RECOVER_PROCESS:
		return nh_hide_process(false);

	default:
		return -ENOTTY;
	}
}
#endif

static bool nh_is_compat(void)
{
#if defined(CONFIG_COMPAT) && defined(TIF_32BIT)
	return test_thread_flag(TIF_32BIT) ? true : false;
#else
	return false;
#endif
}

static long nh_unlocked_ioctl(struct file *filp, unsigned int cmd,
			      unsigned long arg)
{
#ifdef CONFIG_COMPAT
	if (nh_is_compat())
		return nh_ioctl32(cmd, arg);
#endif
	return nh_ioctl64(cmd, arg);
}

static const struct file_operations nh_fops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = nh_unlocked_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl = nh_unlocked_ioctl,
#endif
};

/* ------------------------------------------------------------------ */
/* Random 6-char device name (same alphabet as the reference module)  */
/* ------------------------------------------------------------------ */
static void nh_gen_name(char *out)
{
	static const char cs[] = "ABCDEFGNY";
	int i;

	for (i = 0; i < NH_NAME_LEN; i++) {
		u32 v;

		get_random_bytes(&v, sizeof(v));
		out[i] = cs[v % (sizeof(cs) - 1)];
	}
	out[NH_NAME_LEN] = '\0';
}

/* ------------------------------------------------------------------ */
/* Init / exit - single instance, full unwind, no self-unlinking      */
/* ------------------------------------------------------------------ */
static int __init nh_init(void)
{
	int ret;

	/* ABI layout guards - must match the client header byte for byte */
	BUILD_BUG_ON(sizeof(struct nh_hwbp_info) != 360);
	BUILD_BUG_ON(sizeof(struct nh_regs_info) != 272);
	BUILD_BUG_ON(sizeof(struct nh_hit_item) != 296);
	BUILD_BUG_ON(sizeof(struct nh_hwbp_hit_args) != 32);
#ifdef CONFIG_COMPAT
	BUILD_BUG_ON(sizeof(struct nh_hwbp_info32) != 352);
	BUILD_BUG_ON(sizeof(struct nh_hit_item32) != 288);
	BUILD_BUG_ON(sizeof(struct nh_hwbp_hit_args32) != 20);
#endif

	nh_gen_name(nh_devname);

	ret = alloc_chrdev_region(&nh_devt, 0, 1, nh_devname);
	if (ret)
		return ret;

	cdev_init(&nh_cdev, &nh_fops);
	nh_cdev.owner = THIS_MODULE;

	ret = cdev_add(&nh_cdev, nh_devt, 1);
	if (ret)
		goto err_region;

	/*
	 * Fixed class name = single-instance lock. A second insert gets
	 * -EEXIST here and unwinds below; nothing is left half-registered.
	 */
	nh_class = class_create(THIS_MODULE, "nhdrv");
	if (IS_ERR(nh_class)) {
		ret = PTR_ERR(nh_class);
		nh_class = NULL;
		goto err_cdev;
	}

	nh_device = device_create(nh_class, NULL, nh_devt, NULL, "%s",
				  nh_devname);
	if (IS_ERR(nh_device)) {
		ret = PTR_ERR(nh_device);
		nh_device = NULL;
		goto err_class;
	}

	return 0;

err_class:
	class_destroy(nh_class);
	nh_class = NULL;
err_cdev:
	cdev_del(&nh_cdev);
err_region:
	unregister_chrdev_region(nh_devt, 1);
	return ret;
}

static void __exit nh_exit(void)
{
	/* drop every perf hw_breakpoint before the module goes away */
	nh_hwbp_clear_all();

	if (nh_device)
		device_destroy(nh_class, nh_devt);
	if (nh_class)
		class_destroy(nh_class);
	cdev_del(&nh_cdev);
	unregister_chrdev_region(nh_devt, 1);
}

module_init(nh_init);
module_exit(nh_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("nh memory access driver");
MODULE_VERSION("1.2.0");
