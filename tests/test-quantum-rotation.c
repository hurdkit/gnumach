/*
 *  Copyright (C) 2026 Free Software Foundation
 *
 * This program is free software ; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation ; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY ; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with the program ; if not, write to the Free Software
 * Foundation, Inc., 675 Mass Ave, Cambridge, MA 02139, USA.
 */

/*
 * Threads which compute and have the same priority take turns, a quantum each.
 *
 * Each processor set gets one such thread more than it has processors, so that
 * one of them always waits, and each thread measures how long it waits.  The
 * limit holds where the priorities do not change: with fixed priorities, and
 * for timesharing threads at the lowest priority, which their usage cannot
 * make any worse.  At other priorities a timesharing thread waits until the
 * usage of the others has made up for its own, which can take many quanta.
 * That case is only shown.
 *
 * The scheduler's own thread, which runs several times a second, makes the
 * threads of the first processor take turns as well.
 */

#include <syscalls.h>
#include <testlib.h>

#include <mach/host_info.h>
#include <mach/mach_types.h>
#include <mach/policy.h>
#include <mach/processor_info.h>

#include <mach.user.h>
#include <mach_host.user.h>

#define RUN_MS		2000
#define MAX_RUNNERS	17

#define PRI_LOWEST	64
#define PRI_USUAL	25
#define PRI_FIXED	40

static struct runner
{
  volatile unsigned int last;	/* when the thread ran last */
  volatile unsigned int waits, waited, longest;
  volatile int done;
} __attribute__((aligned(64))) runners[MAX_RUNNERS];

static volatile int go, stop;
static unsigned int per_ms;	/* units of now() in a millisecond */
static unsigned int min_wait;	/* less is not a wait, but an interrupt */
static unsigned int min_quantum;
static unsigned int failures;

/* In units of 1024 cycles, so that 32 bits last for the test.  */
static unsigned int now(void)
{
  unsigned int low, high;

  __asm__ volatile("rdtsc" : "=a" (low), "=d" (high));
  return high << 22 | low >> 10;
}

static void ran_at(struct runner *r, unsigned int time)
{
  int wait = time - r->last;

  if (wait > (int)min_wait) {
    r->waits++;
    r->waited += wait;
    if ((unsigned int)wait > r->longest)
      r->longest = wait;
  }
  r->last = time;
}

static void run(void *arg)
{
  struct runner *r = arg;

  while (!go)
    ;
  while (!stop)
    ran_at(r, now());
  r->done = 1;
  thread_terminate(mach_thread_self());
  FAILURE("thread_terminate");
}

static void calibrate(void)
{
  struct host_sched_info info;
  mach_msg_type_number_t count = HOST_SCHED_INFO_COUNT;
  time_value_t from, to;
  unsigned int start, units, ms;
  int err;

  err = host_info(mach_host_self(), HOST_SCHED_INFO, (host_info_t)&info,
                  &count);
  ASSERT_RET(err, "host_info");
  min_quantum = info.min_quantum;
  ASSERT(min_quantum > 0, "no quantum");

  err = host_get_time(mach_host_self(), &from);
  ASSERT_RET(err, "host_get_time");
  start = now();
  msleep(1000);
  units = now() - start;
  err = host_get_time(mach_host_self(), &to);
  ASSERT_RET(err, "host_get_time");
  ms = (to.seconds - from.seconds) * 1000
       + (to.microseconds - from.microseconds) / 1000;
  per_ms = units / ms;
  ASSERT(per_ms > 0, "the cycle counter does not count");
  min_wait = min_quantum * per_ms / 2;
}

static void take_turns(processor_set_t set, boolean_t assign,
                       unsigned int processors, const char *name,
                       int policy, int priority, boolean_t check)
{
  /* With one thread waiting, a processor's quantum is at most the minimum
     times the number of processors.  Twice that leaves room for clock ticks
     which come late.  */
  unsigned int limit = 2 * processors * min_quantum;
  unsigned int waits = 0, average = 0, longest = 0, start, end;
  unsigned int i, n = processors + 1;
  int err;

  go = stop = 0;
  for (i = 0; i < n; i++) {
    struct runner *r = &runners[i];
    thread_t thread;

    r->waits = r->waited = r->longest = 0;
    r->done = 0;
    thread = test_thread_start(mach_task_self(), run, r);
    if (assign) {
      err = thread_assign(thread, set);
      ASSERT_RET(err, "thread_assign");
    }
    if (policy != POLICY_TIMESHARE) {
      err = thread_policy(thread, policy, min_quantum);
      ASSERT_RET(err, "thread_policy");
    }
    err = thread_priority(thread, priority, FALSE);
    ASSERT_RET(err, "thread_priority");
  }

  start = now();
  for (i = 0; i < n; i++)
    runners[i].last = start;
  go = 1;
  msleep(RUN_MS);
  end = now();
  stop = 1;
  for (i = 0; i < n; i++)
    while (!runners[i].done)
      msleep(10);

  for (i = 0; i < n; i++) {
    struct runner *r = &runners[i];

    ran_at(r, end);	/* it may have waited until the end */
    waits += r->waits;
    if (r->waits > 0 && r->waited / r->waits > average)
      average = r->waited / r->waits;
    if (r->longest > longest)
      longest = r->longest;
  }
  average /= per_ms;
  printf("quantum rotation, %s: %u waits, on average up to %u ms,"
         " the longest %u ms, limit %u ms: %s\n",
         name, waits, average, longest / per_ms, limit,
         !check ? "not checked" : average <= limit ? "right" : "TOO LONG");
  if (check && average > limit)
    failures++;
}

/* ASSIGN: threads do not start in this set.  A kernel for one processor has no
   other sets, and no thread_assign.  */
static void test_set(processor_set_t set, boolean_t assign,
                     unsigned int processors)
{
  int err;

  printf("quantum rotation: a set of %u processors, a quantum of %u ms\n",
         processors, min_quantum);
  take_turns(set, assign, processors, "timesharing at the lowest priority",
             POLICY_TIMESHARE, PRI_LOWEST, TRUE);
  take_turns(set, assign, processors, "timesharing at the usual priority",
             POLICY_TIMESHARE, PRI_USUAL, FALSE);

  err = processor_set_policy_enable(set, POLICY_FIXEDPRI);
  ASSERT_RET(err, "processor_set_policy_enable");
  take_turns(set, assign, processors, "fixed priority", POLICY_FIXEDPRI,
             PRI_FIXED, TRUE);
  /* The scheduler looks at the queue in another way now.  */
  take_turns(set, assign, processors,
             "timesharing at the lowest priority, fixed ones allowed",
             POLICY_TIMESHARE, PRI_LOWEST, TRUE);
  err = processor_set_policy_disable(set, POLICY_FIXEDPRI, TRUE);
  ASSERT_RET(err, "processor_set_policy_disable");
}

int main(int argc, char *argv[], int envc, char *envp[])
{
  processor_set_name_array_t names = 0;
  mach_msg_type_number_t nnames = 0;
  mach_port_t own = MACH_PORT_NULL;
  int err;

  calibrate();
  err = task_get_assignment(mach_task_self(), &own);
  ASSERT_RET(err, "task_get_assignment");
  err = host_processor_sets(mach_host_self(), &names, &nnames);
  ASSERT_RET(err, "host_processor_sets");
  for (mach_msg_type_number_t i = 0; i < nnames; i++) {
    struct processor_set_basic_info info;
    mach_msg_type_number_t count = PROCESSOR_SET_BASIC_INFO_COUNT;
    processor_set_t set;
    mach_port_t host;

    err = processor_set_info(names[i], PROCESSOR_SET_BASIC_INFO, &host,
                             (processor_set_info_t)&info, &count);
    ASSERT_RET(err, "processor_set_info");
    if (info.processor_count == 0)
      continue;
    ASSERT(info.processor_count < MAX_RUNNERS, "too many processors");
    err = host_processor_set_priv(host_priv(), names[i], &set);
    ASSERT_RET(err, "host_processor_set_priv");
    test_set(set, names[i] != own, info.processor_count);
  }
  ASSERT(failures == 0, "threads of equal priority do not take turns");
  return 0;
}
