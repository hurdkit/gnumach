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

#include <syscalls.h>
#include <testlib.h>

#include <mach/mach_types.h>
#include <mach.user.h>
#include <mach_host.user.h>
#include <gnumach.user.h>

#ifndef GSYNC_TIMED
# define GSYNC_TIMED       0x04
# define GSYNC_BROADCAST   0x08
#endif

/*
 * gsync_requeue moves waiters from one address to another.  Check that it
 * moves the ones it is asked to, that they stay there until woken or out of
 * time, and that it does no harm when there is nobody to move.
 */

/* Taken once: threads which ask for it in a loop can stop the kernel,
   which is not what is tested here. */
static mach_port_t self_task;

/* Addresses in one page: those 512 bytes apart share a hash bucket. */
static volatile unsigned int words[1024] __attribute__((aligned(4096)));
#define ADDR(i)		((vm_offset_t)&words[i])

#define SETTLE_MS	200
/* Longer than any one slice of a wait. */
#define SLICES_MS	1500

static void set_value(vm_offset_t addr, unsigned int value)
{
  *(volatile unsigned int *)addr = value;
}

static volatile unsigned int returned;
static volatile unsigned int failed;
static volatile int last_error;

static void waiter(void *arg)
{
  int err = gsync_wait(self_task, (vm_offset_t)arg, 0, 0, 0, 0);
  if (err != KERN_SUCCESS) {
    last_error = err;
    __atomic_add_fetch(&failed, 1, __ATOMIC_RELAXED);
  }
  __atomic_add_fetch(&returned, 1, __ATOMIC_RELAXED);
  thread_terminate(mach_thread_self());
  FAILURE("thread_terminate");
}

static void start_waiters(vm_offset_t addr, int count)
{
  for (int i = 0; i < count; i++)
    test_thread_start(self_task, waiter, (void *)addr);
}

static void reset_counts(void)
{
  returned = 0;
  failed = 0;
}

/* Exactly COUNT waiters have returned, all of them woken. */
static void expect(unsigned int count, const char *what)
{
  msleep(SETTLE_MS);
  if (returned != count || failed != 0)
    printf("%s: %u returned, %u of them with error 0x%x, expected %u\n",
           what, returned, failed, last_error, count);
  ASSERT(returned == count && failed == 0, what);
}

static void requeue(vm_offset_t from, vm_offset_t to, boolean_t wake_one,
                    int flags)
{
  int err = gsync_requeue(self_task, from, to, wake_one, flags);
  ASSERT_RET(err, "gsync_requeue");
}

static void wake_all(vm_offset_t addr)
{
  int err = gsync_wake(self_task, addr, 0, GSYNC_BROADCAST);
  ASSERT_RET(err, "gsync_wake");
}

/* Nothing waits on FROM: the queues must stay usable. */
static void test_nobody(vm_offset_t from, vm_offset_t to)
{
  reset_counts();
  requeue(from, to, FALSE, 0);
  requeue(from, to, TRUE, 0);
  requeue(from, to, FALSE, GSYNC_BROADCAST);
  requeue(to, from, TRUE, GSYNC_BROADCAST);

  start_waiters(from, 2);
  start_waiters(to, 2);
  msleep(SETTLE_MS);
  wake_all(from);
  wake_all(to);
  expect(4, "waiting after requeuing nobody");
}

static void test_all(vm_offset_t from, vm_offset_t to)
{
  reset_counts();
  start_waiters(from, 3);
  start_waiters(to, 2);
  msleep(SETTLE_MS);

  requeue(from, to, FALSE, GSYNC_BROADCAST);
  /* The moved waiters no longer care about the value at FROM. */
  set_value(from, 1);
  msleep(SLICES_MS);
  wake_all(from);
  expect(0, "waiters left the destination early");
  set_value(from, 0);

  wake_all(to);
  expect(5, "waking the destination");
}

static void test_wake_one(vm_offset_t from, vm_offset_t to)
{
  reset_counts();
  start_waiters(from, 3);
  msleep(SETTLE_MS);

  requeue(from, to, TRUE, GSYNC_BROADCAST);
  expect(1, "requeue did not wake one waiter");
  wake_all(from);
  expect(1, "a waiter was left behind");
  wake_all(to);
  expect(3, "waking the destination after waking one");
}

static void test_one(vm_offset_t from, vm_offset_t to)
{
  reset_counts();
  start_waiters(from, 2);
  msleep(SETTLE_MS);

  requeue(from, to, FALSE, 0);
  wake_all(to);
  expect(1, "requeue of one waiter");
  wake_all(from);
  expect(2, "waking the waiter left behind");
}

static void test_same_address(vm_offset_t addr)
{
  reset_counts();
  start_waiters(addr, 3);
  msleep(SETTLE_MS);

  requeue(addr, addr, FALSE, GSYNC_BROADCAST);
  msleep(SLICES_MS);
  wake_all(addr);
  expect(3, "requeue to the same address");
}

/* A waiter which was moved still times out, after its own time. */
static volatile int timed_result;
static volatile int timed_done;

static void timed_waiter(void *arg)
{
  timed_result = gsync_wait(self_task, (vm_offset_t)arg, 0, 0, 1000,
                            GSYNC_TIMED);
  timed_done = 1;
  thread_terminate(mach_thread_self());
  FAILURE("thread_terminate");
}

static void test_timed(vm_offset_t from, vm_offset_t to)
{
  timed_done = 0;
  test_thread_start(self_task, timed_waiter, (void *)from);
  msleep(SETTLE_MS);

  requeue(from, to, FALSE, 0);
  set_value(from, 1);
  msleep(SETTLE_MS);
  ASSERT(!timed_done, "a moved waiter returned before its time");
  msleep(SLICES_MS);
  ASSERT(timed_done, "a moved waiter did not time out");
  ASSERT(timed_result == KERN_TIMEDOUT, "a moved waiter returned an error");
  set_value(from, 0);
}

/*
 * A timed wait of a moved waiter ends no earlier than one of a waiter which
 * was not moved.  A kernel which counts such a wait in clock ticks alone can
 * end both up to a tick early; one with a finer deadline may end neither
 * early.  Plain waits tell which kernel this is.
 */
#define TIMED_MS	60
#define PLAIN_ROUNDS	50
#define MOVED_ROUNDS	200
#define TICK_US		10000

static uint32_t cycles_per_ms;

static uint32_t cycles(void)
{
  uint32_t low, high;

  __asm__ volatile("rdtsc" : "=a" (low), "=d" (high));
  return low;
}

/* The kernel's time in microseconds.  It wraps around, which does not matter
   for a difference. */
static uint32_t uptime(void)
{
  time_value64_t t;
  int err = host_get_uptime64(mach_host_self(), &t);

  ASSERT_RET(err, "host_get_uptime64");
  return (uint32_t)t.seconds * 1000000 + (uint32_t)t.nanoseconds / 1000;
}

static volatile uint32_t wait_delay;
static volatile uint32_t wait_took;

/* Wait at another point of a tick each time. */
static void measured_waiter(void *arg)
{
  uint32_t begin = cycles(), start;

  while (cycles() - begin < wait_delay)
    ;
  start = uptime();
  timed_result = gsync_wait(self_task, (vm_offset_t)arg, 0, 0, TIMED_MS,
                            GSYNC_TIMED);
  wait_took = uptime() - start;
  timed_done = 1;
  thread_terminate(mach_thread_self());
  FAILURE("thread_terminate");
}

/* Whether the waiter was moved, if asked to move it. */
static boolean_t measured_wait(vm_offset_t from, vm_offset_t to,
                               boolean_t move, int round)
{
  boolean_t moved = FALSE;

  timed_done = 0;
  wait_delay = round % 40 * (cycles_per_ms / 2);
  test_thread_start(self_task, measured_waiter, (void *)from);
  while (!timed_done)
    {
      if (move && !moved)
        moved = gsync_requeue(self_task, from, to, FALSE, 0)
                == KERN_SUCCESS;
      msleep(1);
    }
  ASSERT(timed_result == KERN_TIMEDOUT, "a timed wait did not time out");
  return moved;
}

static void test_moved_time(vm_offset_t from, vm_offset_t to)
{
  uint32_t start = uptime(), start_cycles = cycles();
  unsigned int plain_early = 0, moved = 0, early = 0, far_early = 0;
  uint32_t shortest = -1;

  /* Only for the length of the delays, it need not be exact. */
  msleep(100);
  cycles_per_ms = (cycles() - start_cycles) / ((uptime() - start) / 1000);

  for (int i = 0; i < PLAIN_ROUNDS; i++)
    {
      measured_wait(from, to, FALSE, i);
      if (wait_took < TIMED_MS * 1000)
        plain_early++;
    }
  for (int i = 0; i < MOVED_ROUNDS; i++)
    {
      if (!measured_wait(from, to, TRUE, i))
        continue;
      moved++;
      if (wait_took < shortest)
        shortest = wait_took;
      if (wait_took < TIMED_MS * 1000)
        early++;
      if (wait_took + TICK_US < TIMED_MS * 1000)
        far_early++;
    }
  printf("waits of %d ms: %u of %d not moved too short; %u moved, the shortest "
         "%u us, %u too short, %u by more than a tick\n", TIMED_MS, plain_early,
         PLAIN_ROUNDS, moved, (unsigned)shortest, early, far_early);
  ASSERT(moved > MOVED_ROUNDS / 2, "hardly any waiter was moved");
  if (plain_early == 0)
    ASSERT(early == 0, "a moved waiter's time ended early");
  else
    ASSERT(far_early == 0, "a moved waiter's time ended more than a tick early");
}

int main(int argc, char *argv[], int envc, char *envp[])
{
  self_task = mach_task_self();

  /* Another bucket and the same bucket as the first address, both ways. */
  static const int pairs[][2] = { { 0, 1 }, { 1, 0 }, { 0, 128 }, { 128, 0 } };

  for (int i = 0; i < 4; i++) {
    vm_offset_t from = ADDR(pairs[i][0]);
    vm_offset_t to = ADDR(pairs[i][1]);

    printf("requeue from word %d to word %d\n", pairs[i][0], pairs[i][1]);
    test_nobody(from, to);
    test_all(from, to);
    test_wake_one(from, to);
    test_one(from, to);
    test_timed(from, to);
  }
  test_same_address(ADDR(0));
  test_moved_time(ADDR(0), ADDR(1));
  return 0;
}
