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
 * A thread which has computed for a second gets the processor again soon
 * when others begin to compute which have not.
 *
 * Its usage makes its priority worse than theirs, and as it waits only
 * ageing makes it better again.  The thread sleeps for a moment just when
 * the others begin, as one does which waits for a lock or for a timer, and
 * measures how much later than asked for it runs again.
 *
 * The usage which thread_info tells is aged, too, but once a second: that of
 * a thread which does nothing but compute stays near the whole processor.
 */

#include <syscalls.h>
#include <testlib.h>

#include <mach/host_info.h>
#include <mach/mach_types.h>
#include <mach/processor_info.h>
#include <mach/thread_info.h>

#include <mach.user.h>
#include <mach_host.user.h>
#include <gnumach.user.h>

#ifndef GSYNC_BROADCAST
# define GSYNC_BROADCAST	0x08
#endif

#define OTHERS		3	/* for each processor */
#define MAX_OTHERS	(16 * OTHERS)
#define ROUNDS		5
#define REST_MS		1000
#define ALONE_MS	1000
#define SLEEP_MS	10
#define LIMIT_MS	1000
#define USAGE_LOOKS	30	/* one every 300 ms */
#define USAGE_SETTLES	20	/* so many looks until the usage has settled */

static volatile unsigned int begun;	/* rounds */
static volatile int compute;
static volatile unsigned int resting;

/* In microseconds.  */
static uint64_t uptime(void)
{
  time_value64_t t;
  int err = host_get_uptime64(mach_host_self(), &t);

  ASSERT_RET(err, "host_get_uptime64");
  return (uint64_t)t.seconds * 1000000 + (uint64_t)t.nanoseconds / 1000;
}

/* Every look at the time leaves a reply port behind, so look seldom enough
   not to fill the memory with them.  */
static void compute_for(unsigned int ms)
{
  uint64_t start = uptime();

  while (uptime() - start < (uint64_t)ms * 1000)
    for (volatile int i = 0; i < 100000; i++)
      ;
}

static void check_told_usage(void)
{
  int least = TH_USAGE_SCALE * 100, most = 0;

  for (int i = 0; i < USAGE_LOOKS; i++) {
    struct thread_basic_info info;
    mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
    int err;

    compute_for(300);
    err = thread_info(mach_thread_self(), THREAD_BASIC_INFO,
                      (thread_info_t)&info, &count);
    ASSERT_RET(err, "thread_info");
    if (i < USAGE_SETTLES)
      continue;
    if (info.cpu_usage < least)
      least = info.cpu_usage;
    if (info.cpu_usage > most)
      most = info.cpu_usage;
  }
  printf("ageing: a thread which only computes is said to use %d to %d of %d\n",
         least, most, TH_USAGE_SCALE);
  ASSERT(least > TH_USAGE_SCALE * 8 / 10, "the usage told is too small");
  ASSERT(most < TH_USAGE_SCALE * 11 / 10, "the usage told is too large");
}

static void other(void *arg)
{
  unsigned int seen = 0;

  while (1) {
    __atomic_add_fetch(&resting, 1, __ATOMIC_SEQ_CST);
    while (begun == seen)
      gsync_wait(mach_task_self(), (vm_offset_t)&begun, seen, 0, 0, 0);
    seen = begun;
    while (compute)
      ;
  }
}

int main(int argc, char *argv[], int envc, char *envp[])
{
  struct processor_set_basic_info info;
  mach_msg_type_number_t count = PROCESSOR_SET_BASIC_INFO_COUNT;
  mach_port_t set, host = MACH_PORT_NULL;
  unsigned int others, too_late = 0;
  int err;

  err = processor_set_default(mach_host_self(), &set);
  ASSERT_RET(err, "processor_set_default");
  err = processor_set_info(set, PROCESSOR_SET_BASIC_INFO, &host,
                           (processor_set_info_t)&info, &count);
  ASSERT_RET(err, "processor_set_info");
  others = OTHERS * info.processor_count;
  ASSERT(others <= MAX_OTHERS, "too many processors for this test");
  printf("ageing: %d processors, %u threads begin to compute\n",
         info.processor_count, others);

  for (unsigned int i = 0; i < others; i++)
    test_thread_start(mach_task_self(), other, NULL);

  for (int round = 0; round < ROUNDS; round++) {
    uint64_t start;
    unsigned int late;

    while (resting < others)
      msleep(10);
    resting = 0;
    msleep(REST_MS);

    compute_for(ALONE_MS);

    /* The others may displace this thread before gsync_wake returns.  */
    start = uptime();
    compute = 1;
    begun++;
    err = gsync_wake(mach_task_self(), (vm_offset_t)&begun, 0, GSYNC_BROADCAST);
    ASSERT_RET(err, "gsync_wake");
    msleep(SLEEP_MS);
    late = (unsigned int)(uptime() - start) / 1000 - SLEEP_MS;
    compute = 0;

    printf("ageing: a thread which computed for %d ms and slept for %d ms runs"
           " %u ms late\n", ALONE_MS, SLEEP_MS, late);
    if (late > LIMIT_MS)
      too_late++;
  }

  while (resting < others)
    msleep(10);
  check_told_usage();
  ASSERT(too_late <= ROUNDS / 2, "a thread which has computed waits too long");
  return 0;
}
