// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2013-2015,2017,2019, The Linux Foundation. All rights reserved.
 */

#define pr_fmt(fmt) "cpu-boost: " fmt

#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/cpufreq.h>
#include <linux/cpu.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/input.h>
#include <linux/time.h>
#include <linux/sysfs.h>
#include <linux/string.h>
#include <linux/cpumask.h>
#include <linux/cred.h>
#include <linux/uidgid.h>
#include <linux/sched/signal.h>
#if IS_BUILTIN(CONFIG_DRM)
#include <drm/drm_notifier_mi.h>
#endif

#define cpu_boost_attr_rw(_name)		\
static struct kobj_attribute _name##_attr =	\
__ATTR(_name, 0644, show_##_name, store_##_name)

#define show_one(file_name)			\
static ssize_t show_##file_name			\
(struct kobject *kobj, struct kobj_attribute *attr, char *buf)	\
{								\
	return scnprintf(buf, PAGE_SIZE, "%u\n", file_name);	\
}

#define store_one(file_name)					\
static ssize_t store_##file_name				\
(struct kobject *kobj, struct kobj_attribute *attr,		\
const char *buf, size_t count)					\
{								\
								\
	sscanf(buf, "%u", &file_name);				\
	return count;						\
}

struct cpu_sync {
	int cpu;
	unsigned int input_boost_min;
	unsigned int input_boost_freq;
};

static DEFINE_PER_CPU(struct cpu_sync, sync_info);
static struct workqueue_struct *cpu_boost_wq;

static struct work_struct input_boost_work;

static bool input_boost_enabled;

static unsigned int input_boost_ms = 40;
show_one(input_boost_ms);
store_one(input_boost_ms);
cpu_boost_attr_rw(input_boost_ms);

/*
 * On this device nothing writes sched_boost_on_input at boot (the vendor
 * script's line lives in a branch this target never takes), so an input
 * boost only raised the frequency floor.
 *
 * 1 == FULL_THROTTLE_BOOST was used first, but that also sets the boost
 * policy to SCHED_BOOST_ON_BIG, which makes every task in the system
 * prefer the big cluster for as long as the boost lasts: a global
 * placement change on every touch.  The core_ctl half of full throttle is
 * a no-op here anyway (core_ctl never isolates pins when max_cpus equals
 * the cluster size), so use 3 == RESTRAINED_BOOST instead: it only turns
 * on WALT frequency aggregation for the burst and leaves placement alone.
 */
static unsigned int sched_boost_on_input = 3;
show_one(sched_boost_on_input);
store_one(sched_boost_on_input);
cpu_boost_attr_rw(sched_boost_on_input);

/*
 * The vendor post-boot script writes these nodes.  Without them every write
 * fails and the power-key boost never happens; a wakeup from the power key
 * is the same kind of latency-sensitive path as a touch.
 */
static unsigned int sched_boost_on_powerkey_input;
show_one(sched_boost_on_powerkey_input);
store_one(sched_boost_on_powerkey_input);
cpu_boost_attr_rw(sched_boost_on_powerkey_input);

static unsigned int powerkey_input_boost_ms = 400;
show_one(powerkey_input_boost_ms);
store_one(powerkey_input_boost_ms);
cpu_boost_attr_rw(powerkey_input_boost_ms);

static unsigned int powerkey_input_boost_freq[NR_CPUS];
static ssize_t show_powerkey_input_boost_freq(struct kobject *kobj,
					      struct kobj_attribute *attr,
					      char *buf)
{
	int cpu, cnt = 0;

	for_each_possible_cpu(cpu)
		cnt += snprintf(buf + cnt, PAGE_SIZE - cnt, "%d:%u ",
				cpu, powerkey_input_boost_freq[cpu]);
	cnt += snprintf(buf + cnt, PAGE_SIZE - cnt, "\n");
	return cnt;
}

static ssize_t store_powerkey_input_boost_freq(struct kobject *kobj,
					       struct kobj_attribute *attr,
					       const char *buf, size_t count)
{
	int i, ntokens = 0;
	unsigned int val, cpu;
	const char *cp = buf;

	while ((cp = strpbrk(cp + 1, " :")))
		ntokens++;

	if (!ntokens) {
		if (sscanf(buf, "%u\n", &val) != 1)
			return -EINVAL;
		for_each_possible_cpu(i)
			powerkey_input_boost_freq[i] = val;
		return count;
	}

	if (!(ntokens % 2))
		return -EINVAL;

	cp = buf;
	for (i = 0; i < ntokens; i += 2) {
		if (sscanf(cp, "%u:%u", &cpu, &val) != 2)
			return -EINVAL;
		if (cpu >= num_possible_cpus())
			return -EINVAL;
		powerkey_input_boost_freq[cpu] = val;
		cp = strnchr(cp, PAGE_SIZE - (cp - buf), ' ');
		cp++;
	}

	return count;
}
cpu_boost_attr_rw(powerkey_input_boost_freq);

/* the boost type we currently hold a reference to, 0 when none */
static int sched_boost_active;

static struct delayed_work input_boost_rem;
static struct work_struct powerkey_boost_work;
/* Serialize event admission with the display transition, not policy work. */
static DEFINE_SPINLOCK(input_lock);
static bool panel_blank;
static u64 last_input_time;
#define MIN_INPUT_INTERVAL (150 * USEC_PER_MSEC)

static ssize_t store_input_boost_freq(struct kobject *kobj,
				      struct kobj_attribute *attr,
				      const char *buf, size_t count)
{
	int i, ntokens = 0;
	unsigned int val, cpu;
	const char *cp = buf;
	bool enabled = false;

	while ((cp = strpbrk(cp + 1, " :")))
		ntokens++;

	/* single number: apply to all CPUs */
	if (!ntokens) {
		if (sscanf(buf, "%u\n", &val) != 1)
			return -EINVAL;
		for_each_possible_cpu(i)
			per_cpu(sync_info, i).input_boost_freq = val;
		goto check_enable;
	}

	/* CPU:value pair */
	if (!(ntokens % 2))
		return -EINVAL;

	cp = buf;
	for (i = 0; i < ntokens; i += 2) {
		if (sscanf(cp, "%u:%u", &cpu, &val) != 2)
			return -EINVAL;
		if (cpu >= num_possible_cpus())
			return -EINVAL;

		per_cpu(sync_info, cpu).input_boost_freq = val;
		cp = strnchr(cp, PAGE_SIZE - (cp - buf), ' ');
		cp++;
	}

check_enable:
	for_each_possible_cpu(i) {
		if (per_cpu(sync_info, i).input_boost_freq) {
			enabled = true;
			break;
		}
	}
	WRITE_ONCE(input_boost_enabled, enabled);

	return count;
}

static ssize_t show_input_boost_freq(struct kobject *kobj,
				     struct kobj_attribute *attr, char *buf)
{
	int cnt = 0, cpu;
	struct cpu_sync *s;

	for_each_possible_cpu(cpu) {
		s = &per_cpu(sync_info, cpu);
		cnt += snprintf(buf + cnt, PAGE_SIZE - cnt,
				"%d:%u ", cpu, s->input_boost_freq);
	}
	cnt += snprintf(buf + cnt, PAGE_SIZE - cnt, "\n");
	return cnt;
}

cpu_boost_attr_rw(input_boost_freq);

/*
 * The CPUFREQ_ADJUST notifier is used to override the current policy min to
 * make sure policy min >= boost_min. The cpufreq framework then does the job
 * of enforcing the new policy.
 */
static int boost_adjust_notify(struct notifier_block *nb, unsigned long val,
				void *data)
{
	struct cpufreq_policy *policy = data;
	unsigned int cpu = policy->cpu;
	struct cpu_sync *s = &per_cpu(sync_info, cpu);
	unsigned int ib_min = READ_ONCE(s->input_boost_min);

	switch (val) {
	case CPUFREQ_ADJUST:
		if (!ib_min)
			break;

		pr_debug("CPU%u policy min before boost: %u kHz\n",
			 cpu, policy->min);
		pr_debug("CPU%u boost min: %u kHz\n", cpu, ib_min);

		/* A boost must not raise an existing policy/thermal ceiling. */
		cpufreq_verify_within_limits(policy, min(ib_min, policy->max),
					     policy->max);

		pr_debug("CPU%u policy min after boost: %u kHz\n",
			 cpu, policy->min);
		break;
	}

	return NOTIFY_OK;
}

static struct notifier_block boost_adjust_nb = {
	.notifier_call = boost_adjust_notify,
};

static void update_policy_online(void)
{
	unsigned int i;

	/* Re-evaluate policy to trigger adjust notifier for online CPUs */
	get_online_cpus();
	for_each_online_cpu(i) {
		struct cpufreq_policy *policy = cpufreq_cpu_get_raw(i);

		/* The whole cluster shares a single policy. */
		if (policy && policy->cpu == i)
			cpufreq_update_policy(i);
	}
	put_online_cpus();
}

/*
 * The system UI and the launcher own the gesture animation itself.  The app
 * that has just been interrupted is still runnable for a moment and competes
 * with them for the same CPUs, so while an input boost is in flight give
 * their threads a nice head start and drop it again when the boost expires.
 *
 * Match on the thread group leader's comm, not on the UID: uid 1000 also
 * owns system_server, surfaceflinger and dozens of vendor daemons, and
 * boosting all of those (~1500 threads) starves everything else.
 */
#define BBG_UI_COMM_SYSTEMUI	"systemui"
#define BBG_UI_COMM_LAUNCHER	"miui.home"
/* SurfaceFlinger runs the composition of the same animation (40 threads). */
#define BBG_UI_COMM_SURFACEFLINGER "surfaceflinger"
#define BBG_UI_NICE		(-10)
#define BBG_UI_MAX_SAVED	512

static struct {
	struct task_struct *task;
	int saved;
} bb_ui_saved[BBG_UI_MAX_SAVED];
static int bb_ui_nr;
static unsigned long bb_ui_rescan;

static bool bb_ui_comm_matches(const struct task_struct *p)
{
	const char *comm = p->comm;

	return strstr(comm, BBG_UI_COMM_SYSTEMUI) ||
	       strstr(comm, BBG_UI_COMM_LAUNCHER) ||
	       strstr(comm, BBG_UI_COMM_SURFACEFLINGER);
}

/*
 * Only the threads that actually draw the animation deserve the head start.
 * Boosting every thread of the three processes (354 of them, most of them
 * binder pools, io workers, plugin loaders, trackers) put all of that ahead
 * of the app that is being opened.
 */
static bool bb_ui_thread_matches(struct task_struct *p, struct task_struct *t)
{
	const char *c = t->comm;

	if (t == p)			/* main thread */
		return true;
	if (strstr(c, "Render") || strstr(c, "Anim"))
		return true;
	if (strstr(c, "surfaceflinger") || strstr(c, "wmshell"))
		return true;
	if (strstr(c, "hwui") || strstr(c, "raster"))
		return true;
	if (!strcmp(c, "1.ui"))		/* launcher UI thread */
		return true;

	return false;
}

static void bb_ui_nice_boost(void)
{
	struct task_struct *p, *t;
	int i, n, first = bb_ui_nr;

	/* Reuse the current batch during back-to-back gestures. */
	if (first && time_before(jiffies, bb_ui_rescan))
		return;
	bb_ui_rescan = jiffies + msecs_to_jiffies(300);

	rcu_read_lock();
	for_each_process(p) {
		/* Match each process once, not once per binder/worker thread. */
		if ((p->flags & PF_KTHREAD) || !bb_ui_comm_matches(p))
			continue;
		for_each_thread(p, t) {
			int nice;

			if (bb_ui_nr >= BBG_UI_MAX_SAVED)
				goto done;
			if ((t->flags & PF_EXITING) || !bb_ui_thread_matches(p, t))
				continue;
			nice = task_nice(t);
			if (nice <= BBG_UI_NICE)
				continue;
			for (n = 0; n < first; n++)
				if (bb_ui_saved[n].task == t)
					break;
			if (n != first)
				continue;
			get_task_struct(t);
			bb_ui_saved[bb_ui_nr].task = t;
			bb_ui_saved[bb_ui_nr++].saved = nice;
		}
	}
done:
	rcu_read_unlock();

	/* Respect priority changes made by Android during the boost. */
	for (i = first; i < bb_ui_nr; i++) {
		t = bb_ui_saved[i].task;
		if (!(t->flags & PF_EXITING) && task_nice(t) == bb_ui_saved[i].saved)
			set_user_nice(t, BBG_UI_NICE);
	}
}

static void bb_ui_nice_restore(void)
{
	int i;

	for (i = 0; i < bb_ui_nr; i++) {
		/* a thread that died meanwhile keeps the nice until it exits */
		if (!(bb_ui_saved[i].task->flags & PF_EXITING) &&
		    task_nice(bb_ui_saved[i].task) == BBG_UI_NICE)
			set_user_nice(bb_ui_saved[i].task,
				      bb_ui_saved[i].saved);
		put_task_struct(bb_ui_saved[i].task);
	}
	bb_ui_nr = 0;
}

/* Only the ordered boost queue owns the scheduler reference and nice list. */
static void set_input_sched_boost(unsigned int type)
{
	if (type > INT_MAX || type == sched_boost_active)
		return;
	if (sched_boost_active) {
		if (sched_set_boost(-sched_boost_active))
			return;
		sched_boost_active = 0;
	}
	if (type && !sched_set_boost(type))
		sched_boost_active = type;
}

static void do_input_boost_rem(struct work_struct *work)
{
	unsigned int i;

	bb_ui_nice_restore();
	for_each_possible_cpu(i)
		WRITE_ONCE(per_cpu(sync_info, i).input_boost_min, 0);
	update_policy_online();
	set_input_sched_boost(0);
}

/*
 * The vendor post-boot script only programs the little cluster
 * ("0:1344000").  A touch that interrupts a running animation also needs
 * the mid and big clusters to leave their idle frequency, otherwise the
 * wakeup sits behind whatever is already scaling up.  For any cluster the
 * script left at 0, use a fraction of its maximum as the boost floor.
 */
#define INPUT_BOOST_CLUSTER_FLOOR_PCT 80

/* Keep the existing launcher animation window while interactive. */
#define INPUT_BOOST_MIN_MS 400

/*
 * The boost floor is a per-cluster value, not a per-CPU one: cpufreq keeps
 * one policy per cluster and boost_adjust_notify() only reads the policy's
 * first CPU.  Use the highest value programmed for any CPU of the cluster
 * (the vendor script sets cpu6 and cpu7 for the power-key table, not cpu4),
 * and only fall back to a fraction of the cluster maximum when the whole
 * cluster was left at 0.
 */
static unsigned int input_boost_cluster_floor(unsigned int cpu,
					      const unsigned int *freqs)
{
	struct cpufreq_policy *policy = cpufreq_cpu_get_raw(cpu);
	unsigned int best = 0;
	int i;

	if (!policy)
		return 0;

	for_each_cpu(i, policy->cpus)
		best = max(best, freqs[i]);

	if (best)
		return best;

	if (policy->cpuinfo.max_freq)
		return policy->cpuinfo.max_freq *
		       INPUT_BOOST_CLUSTER_FLOOR_PCT / 100;

	return 0;
}

static void do_input_boost(struct work_struct *work)
{
	bool wake = work == &powerkey_boost_work;
	bool changed = false;
	unsigned int i, boost_ms, type, freqs[NR_CPUS];

	if (!wake && READ_ONCE(panel_blank))
		return;

	if (wake) {
		bb_ui_nice_restore();
		boost_ms = READ_ONCE(powerkey_input_boost_ms);
		type = READ_ONCE(sched_boost_on_powerkey_input);
		for_each_possible_cpu(i)
			freqs[i] = READ_ONCE(powerkey_input_boost_freq[i]);
	} else {
		boost_ms = max_t(unsigned int, INPUT_BOOST_MIN_MS,
				 READ_ONCE(input_boost_ms));
		type = READ_ONCE(sched_boost_on_input);
		for_each_possible_cpu(i)
			freqs[i] = READ_ONCE(per_cpu(sync_info, i).input_boost_freq);
	}

	/* A renewal with unchanged floors only needs to extend the timer. */
	get_online_cpus();
	for_each_possible_cpu(i) {
		unsigned int floor = input_boost_cluster_floor(i, freqs);
		struct cpu_sync *info = &per_cpu(sync_info, i);

		if (READ_ONCE(info->input_boost_min) == floor)
			continue;
		WRITE_ONCE(info->input_boost_min, floor);
		changed = true;
	}
	put_online_cpus();
	if (changed)
		update_policy_online();
	set_input_sched_boost(type);
	if (!wake)
		bb_ui_nice_boost();

	/* A new touch supersedes the wake boost, including its expiry. */
	mod_delayed_work(cpu_boost_wq, &input_boost_rem,
			 msecs_to_jiffies(boost_ms));
}

#if IS_BUILTIN(CONFIG_DRM)
static void clear_panel_boost(struct work_struct *work)
{
	/* No other boost worker can run concurrently on this queue. */
	if (cancel_delayed_work(&input_boost_rem))
		do_input_boost_rem(work);
}
static DECLARE_WORK(panel_clear_work, clear_panel_boost);

static int boost_panel_event(struct notifier_block *nb, unsigned long event,
			     void *data)
{
	struct mi_drm_notifier *ev = data;
	unsigned long flags;
	int mode;
	bool blank;

	if ((event != MI_DRM_EARLY_EVENT_BLANK && event != MI_DRM_EVENT_BLANK) ||
	    !ev || !ev->data || ev->id != MSM_DRM_PRIMARY_DISPLAY)
		return NOTIFY_DONE;
	mode = *(int *)ev->data;
	if (mode < MI_DRM_BLANK_UNBLANK || mode > MI_DRM_BLANK_POWERDOWN)
		return NOTIFY_DONE;
	blank = mode != MI_DRM_BLANK_UNBLANK;

	spin_lock_irqsave(&input_lock, flags);
	if (blank != panel_blank) {
		WRITE_ONCE(panel_blank, blank);
		last_input_time = 0;
		if (blank)
			queue_work(cpu_boost_wq, &panel_clear_work);
	}
	spin_unlock_irqrestore(&input_lock, flags);
	return NOTIFY_OK;
}

static struct notifier_block boost_panel_nb = {
	.notifier_call = boost_panel_event,
};
#endif

static void cpuboost_input_event(struct input_handle *handle,
		unsigned int type, unsigned int code, int value)
{
	unsigned long flags;
	u64 now;

	if (!READ_ONCE(input_boost_enabled))
		return;
	/* Key-capable devices also report sync, switch and status events. */
	if (type == EV_KEY) {
		if (value != 1)
			return;
	} else if (type != EV_ABS || (code != ABS_MT_POSITION_X &&
		   code != ABS_MT_POSITION_Y && code != ABS_X && code != ABS_Y)) {
		return;
	}

	spin_lock_irqsave(&input_lock, flags);
	if (type == EV_KEY && (code == KEY_POWER || code == KEY_WAKEUP)) {
		if (panel_blank || code == KEY_WAKEUP)
			queue_work(cpu_boost_wq, &powerkey_boost_work);
	} else if (!panel_blank) {
		now = ktime_to_us(ktime_get());
		if ((!last_input_time || now - last_input_time >= MIN_INPUT_INTERVAL) &&
		    queue_work(cpu_boost_wq, &input_boost_work))
			last_input_time = now;
	}
	spin_unlock_irqrestore(&input_lock, flags);
}

static int cpuboost_input_connect(struct input_handler *handler,
		struct input_dev *dev, const struct input_device_id *id)
{
	struct input_handle *handle;
	int error;

	handle = kzalloc(sizeof(struct input_handle), GFP_KERNEL);
	if (!handle)
		return -ENOMEM;

	handle->dev = dev;
	handle->handler = handler;
	handle->name = "cpufreq";

	error = input_register_handle(handle);
	if (error)
		goto err2;

	error = input_open_device(handle);
	if (error)
		goto err1;

	return 0;
err1:
	input_unregister_handle(handle);
err2:
	kfree(handle);
	return error;
}

static void cpuboost_input_disconnect(struct input_handle *handle)
{
	input_close_device(handle);
	input_unregister_handle(handle);
	kfree(handle);
}

static const struct input_device_id cpuboost_ids[] = {
	/* multi-touch touchscreen */
	{
		.flags = INPUT_DEVICE_ID_MATCH_EVBIT |
			INPUT_DEVICE_ID_MATCH_ABSBIT,
		.evbit = { BIT_MASK(EV_ABS) },
		.absbit = { [BIT_WORD(ABS_MT_POSITION_X)] =
			BIT_MASK(ABS_MT_POSITION_X) |
			BIT_MASK(ABS_MT_POSITION_Y) },
	},
	/* touchpad */
	{
		.flags = INPUT_DEVICE_ID_MATCH_KEYBIT |
			INPUT_DEVICE_ID_MATCH_ABSBIT,
		.keybit = { [BIT_WORD(BTN_TOUCH)] = BIT_MASK(BTN_TOUCH) },
		.absbit = { [BIT_WORD(ABS_X)] =
			BIT_MASK(ABS_X) | BIT_MASK(ABS_Y) },
	},
	/* Keypad */
	{
		.flags = INPUT_DEVICE_ID_MATCH_EVBIT,
		.evbit = { BIT_MASK(EV_KEY) },
	},
	{ },
};

static struct input_handler cpuboost_input_handler = {
	.event          = cpuboost_input_event,
	.connect        = cpuboost_input_connect,
	.disconnect     = cpuboost_input_disconnect,
	.name           = "cpu-boost",
	.id_table       = cpuboost_ids,
};

struct kobject *cpu_boost_kobj;
static int cpu_boost_init(void)
{
	int cpu, ret;
	struct cpu_sync *s;

	cpu_boost_wq = alloc_ordered_workqueue("cpuboost_wq", WQ_HIGHPRI);
	if (!cpu_boost_wq)
		return -EFAULT;

	INIT_WORK(&input_boost_work, do_input_boost);
	INIT_DELAYED_WORK(&input_boost_rem, do_input_boost_rem);
	INIT_WORK(&powerkey_boost_work, do_input_boost);

	for_each_possible_cpu(cpu) {
		s = &per_cpu(sync_info, cpu);
		s->cpu = cpu;
	}
	cpufreq_register_notifier(&boost_adjust_nb, CPUFREQ_POLICY_NOTIFIER);

	cpu_boost_kobj = kobject_create_and_add("cpu_boost",
						&cpu_subsys.dev_root->kobj);
	if (!cpu_boost_kobj) {
		cpufreq_unregister_notifier(&boost_adjust_nb,
					    CPUFREQ_POLICY_NOTIFIER);
		destroy_workqueue(cpu_boost_wq);
		return -ENOMEM;
	}

	ret = sysfs_create_file(cpu_boost_kobj, &input_boost_ms_attr.attr);
	if (ret)
		pr_err("Failed to create input_boost_ms node: %d\n", ret);

	ret = sysfs_create_file(cpu_boost_kobj, &input_boost_freq_attr.attr);
	if (ret)
		pr_err("Failed to create input_boost_freq node: %d\n", ret);

	ret = sysfs_create_file(cpu_boost_kobj,
				&sched_boost_on_input_attr.attr);
	if (ret)
		pr_err("Failed to create sched_boost_on_input node: %d\n", ret);

	ret = sysfs_create_file(cpu_boost_kobj,
				&sched_boost_on_powerkey_input_attr.attr);
	if (ret)
		pr_err("Failed to create sched_boost_on_powerkey_input node: %d\n",
		       ret);

	ret = sysfs_create_file(cpu_boost_kobj,
				&powerkey_input_boost_ms_attr.attr);
	if (ret)
		pr_err("Failed to create powerkey_input_boost_ms node: %d\n",
		       ret);

	ret = sysfs_create_file(cpu_boost_kobj,
				&powerkey_input_boost_freq_attr.attr);
	if (ret)
		pr_err("Failed to create powerkey_input_boost_freq node: %d\n",
		       ret);

#if IS_BUILTIN(CONFIG_DRM)
	ret = mi_drm_register_client(&boost_panel_nb);
	if (ret)
		pr_warn("panel notifier unavailable: %d\n", ret);
#endif
	return input_register_handler(&cpuboost_input_handler);
}
late_initcall(cpu_boost_init);
