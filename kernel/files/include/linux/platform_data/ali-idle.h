/*
 * Waits on the playback path that must not raise the reported loadavg.
 *
 * TASK_IDLE (= TASK_UNINTERRUPTIBLE | TASK_NOLOAD) is not interruptible, so the
 * semantics are those of the plain uninterruptible waits, but
 * task_contributes_to_load() is false for it and the task is not counted in
 * the load average. Kernel 4.4.302 has no schedule_timeout_idle(), msleep_idle()
 * or usleep_range_idle(); the helpers below are spelled out from msleep(),
 * __wait_event_timeout() and usleep_range() of the same tree (kernel/time/timer.c,
 * include/linux/wait.h), with TASK_IDLE in place of TASK_UNINTERRUPTIBLE.
 *
 * Do not use these for interruptible waits or for mutexes (mutex_lock always
 * sleeps in TASK_UNINTERRUPTIBLE and has no idle variant).
 */
#ifndef __ALI_IDLE_H
#define __ALI_IDLE_H

#include <linux/hrtimer.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/sched.h>
#include <linux/wait.h>

/* schedule_timeout() in TASK_IDLE; returns the jiffies left, as schedule_timeout() does */
static inline long ali_schedule_timeout_idle(long timeout)
{
	set_current_state(TASK_IDLE);
	return schedule_timeout(timeout);
}

/* msleep() in TASK_IDLE: same +1 jiffy rounding, restarted after an early wake-up */
static inline void ali_msleep_idle(unsigned int msecs)
{
	unsigned long timeout = msecs_to_jiffies(msecs) + 1;

	while (timeout)
		timeout = ali_schedule_timeout_idle(timeout);
}

/* usleep_range() in TASK_IDLE (schedule_hrtimeout_range() does not set the state itself) */
static inline void ali_usleep_range_idle(unsigned long min, unsigned long max)
{
	ktime_t kmin = ktime_set(0, min * NSEC_PER_USEC);
	unsigned long delta = (max - min) * NSEC_PER_USEC;

	set_current_state(TASK_IDLE);
	schedule_hrtimeout_range(&kmin, delta, HRTIMER_MODE_REL);
}

/*
 * wait_event_timeout() in TASK_IDLE: same value as wait_event_timeout()
 * (remaining jiffies, 0 on timeout, 1 if the condition held at the start)
 */
#define ali_wait_event_timeout_idle(wq, condition, timeout)			\
({									\
	long __ret = timeout;						\
	might_sleep();							\
	if (!___wait_cond_timeout(condition))				\
		__ret = ___wait_event(wq, ___wait_cond_timeout(condition),	\
				      TASK_IDLE, 0, timeout,			\
				      __ret = schedule_timeout(__ret));		\
	__ret;								\
})

#endif /* __ALI_IDLE_H */
