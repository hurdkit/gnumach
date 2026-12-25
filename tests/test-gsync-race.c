/*
 *  Copyright (C) 2024 Free Software Foundation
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

#include <syscalls.h>
#include <testlib.h>

#include <mach/mach_types.h>
#include <mach/processor_info.h>
#include <mach_host.user.h>
#include <mach.user.h>
#include <gnumach.user.h>

#ifndef GSYNC_TIMED
# define GSYNC_TIMED       0x04
# define GSYNC_MUTATE      0x10
#endif

/*
 * Waiters whose wait slice ends while another processor works on the same
 * hash bucket must not be disturbed: a wait with a budget of a minute may
 * only time out after that minute, and an untimed wait never.  One thread
 * takes the bucket of the address from another processor all the time and
 * one wakes the waiters now and then.
 */

#define WAITERS		8
#define BUDGET_MS	60000
#define RUN_MS		5000

/* Taken once: threads which ask for it in a loop can stop the kernel,
   which is not what is tested here. */
static mach_port_t self_task;

/* Two words 512 bytes apart in one page use the same hash bucket. */
static volatile unsigned int words[1024] __attribute__((aligned(4096)));
#define WORD	((vm_offset_t)&words[0])
#define NOBODY	((vm_offset_t)&words[128])

static volatile unsigned int woken;
static volatile unsigned int bad_returns;
static volatile unsigned int busy_calls;
static volatile int first_bad;

static void count_return(int err)
{
  if (err == KERN_SUCCESS)
    __atomic_add_fetch(&woken, 1, __ATOMIC_RELAXED);
  else {
    first_bad = err;
    __atomic_add_fetch(&bad_returns, 1, __ATOMIC_RELAXED);
  }
}

static void timed_waiter(void *arg)
{
  (void)arg;
  while (1)
    count_return(gsync_wait(self_task, WORD, 0, 0,
                            BUDGET_MS, GSYNC_TIMED));
}

static void untimed_waiter(void *arg)
{
  (void)arg;
  while (1)
    count_return(gsync_wait(self_task, WORD, 0, 0, 0, 0));
}

/*
 * Waking an address which has no waiters holds its bucket while it looks
 * through the waiters in it, and writing the value makes that longer.  The
 * call has no reply: reply ports are never freed in the tests, so a loop
 * without a pause has to use a call like this one.
 */
static void busy_thread(void *arg)
{
  (void)arg;
  while (1) {
    int err = gsync_wake(self_task, NOBODY, 1,
                         GSYNC_MUTATE);
    ASSERT_RET(err, "gsync_wake");
    __atomic_add_fetch(&busy_calls, 1, __ATOMIC_RELAXED);
  }
}

static void waker(void *arg)
{
  (void)arg;
  while (1) {
    msleep(7);
    gsync_wake(self_task, WORD, 0, 0);
  }
}

/* Where there is a second processor set, move THREAD to it, so that it
   runs on another processor than the waiters.  */
static void use_other_processors(thread_t thread)
{
  processor_set_name_array_t psets = 0;
  mach_msg_type_number_t npsets = 0;
  mach_port_t assigned = MACH_PORT_NULL;
  int err;

  err = task_get_assignment(self_task, &assigned);
  ASSERT_RET(err, "task_get_assignment");
  err = host_processor_sets(mach_host_self(), &psets, &npsets);
  ASSERT_RET(err, "host_processor_sets");
  for (mach_msg_type_number_t i = 0; i < npsets; i++) {
    if (psets[i] == assigned)
      continue;
    mach_port_t control = MACH_PORT_NULL;
    err = host_processor_set_priv(host_priv(), psets[i], &control);
    ASSERT_RET(err, "host_processor_set_priv");
    err = thread_assign(thread, control);
    ASSERT_RET(err, "thread_assign");
    printf("the busy thread runs on the other processor set\n");
    return;
  }
  printf("there is no second processor set\n");
}

int main(int argc, char *argv[], int envc, char *envp[])
{
  host_basic_info_data_t hbi;
  mach_msg_type_number_t count = HOST_BASIC_INFO_COUNT;
  int err = host_info(mach_host_self(), HOST_BASIC_INFO,
                      (host_info_t)&hbi, &count);
  ASSERT_RET(err, "host_info");
  if (hbi.avail_cpus < 2) {
    printf("one processor only, nothing to race with\n");
    return 0;
  }

  /* Have the page writable before the kernel writes to it. */
  words[0] = 0;
  words[128] = 0;

  self_task = mach_task_self();

  for (int i = 0; i < WAITERS; i++)
    test_thread_start(self_task, timed_waiter, 0);
  test_thread_start(self_task, untimed_waiter, 0);
  test_thread_start(self_task, waker, 0);
  use_other_processors(test_thread_start(self_task, busy_thread, 0));

  printf("threads started\n");
  msleep(RUN_MS);

  printf("woken %u, unexpected returns %u, last 0x%x, busy calls %u\n",
         woken, bad_returns, first_bad, busy_calls);
  ASSERT(woken > 0, "no waiter was ever woken");
  ASSERT(bad_returns == 0, "a waiter returned before its time");
  return 0;
}
