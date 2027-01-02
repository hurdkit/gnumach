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

/* The processor time of threads that run for less than a clock tick, and
   whether a time ever goes back.  */

#include <syscalls.h>
#include <testlib.h>

#include <mach/thread_info.h>
#include <mach/task_info.h>
#include <mach/processor_info.h>
#include <mach/time_value.h>
#include <mach/vm_param.h>

#include <mach.user.h>
#include <mach_host.user.h>
#include <mach_port.user.h>

static uint32_t cycles_per_us;

static uint64_t
cycles (void)
{
  uint32_t lo, hi;
  asm volatile ("rdtsc" : "=a" (lo), "=d" (hi));
  return ((uint64_t) hi << 32) | lo;
}

static uint32_t
since_us (uint64_t start)
{
  return (cycles () - start) / cycles_per_us;
}

static uint32_t
uptime_us (void)
{
  time_value64_t t;
  ASSERT_RET (host_get_uptime64 (mach_host_self (), &t), "host_get_uptime64");
  return (uint32_t) t.seconds * 1000000 + (uint32_t) t.nanoseconds / 1000;
}

static void
calibrate (void)
{
  uint32_t t = uptime_us ();
  uint64_t c = cycles ();
  msleep (300);
  uint32_t dt = uptime_us () - t;
  cycles_per_us = (uint32_t) (cycles () - c) / dt;
  printf ("%u cycles in a microsecond\n", cycles_per_us);
  ASSERT (cycles_per_us, "the time stamp counter does not count");
}

struct times { uint64_t user, system; };

static struct times
thread_times (thread_t thread)
{
  struct thread_basic_info i;
  mach_msg_type_number_t n = THREAD_BASIC_INFO_COUNT;
  ASSERT_RET (thread_info (thread, THREAD_BASIC_INFO, (thread_info_t) &i, &n), "thread_info");
  return (struct times) { i.user_time.seconds * 1000000ULL + i.user_time.microseconds,
			  i.system_time.seconds * 1000000ULL + i.system_time.microseconds };
}

/* The time of this task's threads, and of those that have ended.  In this
   order a thread that ends meanwhile counts twice, and never not at all.  */
static uint64_t
task_time (void)
{
  struct task_basic_info b;
  struct task_thread_times_info t;
  mach_msg_type_number_t n = TASK_THREAD_TIMES_INFO_COUNT;
  ASSERT_RET (task_info (mach_task_self (), TASK_THREAD_TIMES_INFO, (task_info_t) &t, &n), "TASK_THREAD_TIMES_INFO");
  n = TASK_BASIC_INFO_COUNT;
  ASSERT_RET (task_info (mach_task_self (), TASK_BASIC_INFO, (task_info_t) &b, &n), "TASK_BASIC_INFO");
  return (b.user_time.seconds + b.system_time.seconds + t.user_time.seconds + t.system_time.seconds) * 1000000ULL
	 + b.user_time.microseconds + b.system_time.microseconds + t.user_time.microseconds + t.system_time.microseconds;
}

static void
finish (void)
{
  thread_terminate (mach_thread_self ());
  FAILURE ("thread_terminate");
}

static thread_t
start (void (*routine) (void *), void *arg, mach_port_t set)
{
  thread_t t = test_thread_start (mach_task_self (), routine, arg);
  if (set != MACH_PORT_NULL)
    ASSERT_RET (thread_assign (t, set), "thread_assign");
  return t;
}

/* A thread that wakes up with a clock tick and has stopped before the next
   one comes is never there when the tick looks who is running.  Its time has
   to be as long as for the same work without interruption.  */

struct work { int runs; uint32_t length; uint64_t cycles; volatile int done, go_on; };

static void
compute (void *arg)
{
  struct work *w = arg;
  for (int i = 0; i < w->runs; i++)
    {
      msleep (1);
      uint64_t c = cycles ();
      while (since_us (c) < w->length)
	;
      w->cycles += cycles () - c;
    }
  w->done = 1;
  while (!w->go_on)
    msleep (10);
  finish ();
}

/* Cycles per microsecond of the thread's time.  */
static uint32_t
work_rate (struct work *w)
{
  uint64_t before = task_time ();
  thread_t t = test_thread_start (mach_task_self (), compute, w);

  while (!w->done)
    msleep (50);
  struct times s = thread_times (t);
  uint32_t used = s.user + s.system, after = task_time () - before;
  printf ("%d times %u us: %u thousand cycles, thread: user %u us, system %u us, task: %u us\n",
	  w->runs, w->length, (uint32_t) (w->cycles / 1000), (uint32_t) s.user, (uint32_t) s.system, after);
  ASSERT (used, "the thread has no time at all");

  /* It counts for the task as well, also when the thread has ended.  */
  ASSERT (after >= used, "the task's time is too small");
  w->go_on = 1;
  wait_thread_terminated (t);
  ASSERT (task_time () - before >= after, "the task's time went back when a thread ended");
  return w->cycles / used;
}

static void
test_short_runs (void)
{
  static struct work at_once = { 1, 1000000 }, bit_by_bit = { 100, 3000 };
  uint32_t a = work_rate (&at_once), b = work_rate (&bit_by_bit);

  printf ("cycles per microsecond: %u at once, %u bit by bit\n", a, b);
  ASSERT (b <= a / 100 * 105, "time is missing when a thread runs bit by bit");
  ASSERT (b >= a / 100 * 60, "too much time when a thread runs bit by bit");
}

/* Threads which look at the times of a thread, one of them the thread itself.
   No time may go back from one look to the next, whoever looks, and none may
   be longer than the time that has passed.  */

#define LOOKERS	3
#define LOOKS	20000	/* each of them leaves a reply port behind */

static volatile int looking, wrong;
static int lock;
static struct times first, last;
static uint64_t started;
static volatile thread_t worker;

static void
take (void)
{
  uint64_t c = cycles ();
  while (__atomic_exchange_n (&lock, 1, __ATOMIC_ACQUIRE))
    if (since_us (c) > 200)	/* perhaps it is held on this processor */
      msleep (1);
}

static void
give (void)
{
  __atomic_store_n (&lock, 0, __ATOMIC_RELEASE);
}

static void
looker (void *arg)
{
  for (int i = 0; i < LOOKS; i++)
    {
      take ();
      struct times t = thread_times (worker);
      uint32_t passed = since_us (started);
      if (t.user < last.user || t.system < last.system
	  || t.user + t.system - first.user - first.system > passed + passed / 50 + 20000)
	if (wrong++ < 5)
	  printf ("wrong after %u us: user %u after %u, system %u after %u\n", passed,
		  (uint32_t) t.user, (uint32_t) last.user, (uint32_t) t.system, (uint32_t) last.system);
      last = t;
      give ();
      for (uint64_t c = cycles (); since_us (c) < i % 64;)
	;
    }
  __atomic_sub_fetch (&looking, 1, __ATOMIC_SEQ_CST);
  while (looking)		/* they look at the first one until the end */
    msleep (10);
  finish ();
}

static void
test_order (mach_port_t set)
{
  thread_t t[LOOKERS];

  looking = LOOKERS;
  take ();
  worker = t[0] = start (looker, NULL, MACH_PORT_NULL);
  first = last = thread_times (worker);
  started = cycles ();
  give ();
  t[1] = start (looker, NULL, MACH_PORT_NULL);
  t[2] = start (looker, NULL, set);
  while (looking)
    msleep (50);
  printf ("%d looks at a thread by itself and two others%s: %d wrong, user %u us and system %u us in %u us\n",
	  LOOKERS * LOOKS, set != MACH_PORT_NULL ? ", one of them on another processor" : "", wrong,
	  (uint32_t) (last.user - first.user), (uint32_t) (last.system - first.system), since_us (started));
  ASSERT (!wrong, "a time went back or is too long");
  for (int i = 0; i < LOOKERS; i++)
    wait_thread_terminated (t[i]);
}

/* A set with processors besides the default one, if any.  */
static mach_port_t
find_other_set (void)
{
  processor_set_name_t def;
  processor_set_name_array_t sets;
  mach_msg_type_number_t n;

  ASSERT_RET (processor_set_default (mach_host_self (), &def), "processor_set_default");
  ASSERT_RET (host_processor_sets (mach_host_self (), &sets, &n), "host_processor_sets");
  for (mach_msg_type_number_t i = 0; i < n; i++)
    {
      processor_set_basic_info_data_t info;
      mach_msg_type_number_t count = PROCESSOR_SET_BASIC_INFO_COUNT;
      mach_port_t host, set;
      ASSERT_RET (processor_set_info (sets[i], PROCESSOR_SET_BASIC_INFO, &host, (processor_set_info_t) &info, &count),
		  "processor_set_info");
      if (sets[i] == def || info.processor_count == 0)
	continue;
      ASSERT_RET (host_processor_set_priv (host_priv (), sets[i], &set), "host_processor_set_priv");
      return set;
    }
  return MACH_PORT_NULL;
}

int
main (int argc, char *argv[], int envc, char *envp[])
{
  mach_port_t other = find_other_set ();

  msleep (3000);		/* the kernel measures the counter first */
  calibrate ();
  test_short_runs ();
  test_order (MACH_PORT_NULL);
  if (other != MACH_PORT_NULL)
    test_order (other);
  return 0;
}
