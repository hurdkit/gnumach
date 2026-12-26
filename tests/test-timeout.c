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
 * A timed wait ends on a clock tick.  It must not end before its time, and it
 * should end at the first tick after it: not at the one after that because it
 * began just after a tick, or because its time is just over a whole number of
 * ticks.  The waits here are of 1 to 30 ms, each begun after a delay of another
 * length, so that they start at all points of a tick, some of them after the
 * machine has had nothing to do for a while.
 *
 * The time is that of the kernel, which knows how much of the current tick has
 * passed.  Another clock would not do: on a virtual machine which stood still
 * for a moment, the ticks come faster afterwards.
 */

#include <syscalls.h>
#include <testlib.h>

#include <mach/message.h>
#include <mach/std_types.h>
#include <mach/mach_types.h>

#include <mach.user.h>
#include <mach_port.user.h>
#include <mach_host.user.h>
#include <gnumach.user.h>

#ifndef GSYNC_TIMED
# define GSYNC_TIMED       0x04
#endif

/* One tick of 10 ms and a little for the thread to run again.  */
#define LATE_USEC 15000

/* Nine of ten waits must not be later than this.  Where each ends at the first
   tick after its time, nine of ten are less than 10 ms late.  One which pays
   an extra tick ends up to 20 ms late, and nine of ten only within 15 ms.  */
#define NINE_IN_TEN_USEC 12000

#define ROUNDS 1200

static int32_t overs[ROUNDS];

static uint32_t word;
static uint32_t cycles_per_ms;
static mach_port_t silent;
static uint32_t seed = 1;

static uint32_t cycles(void)
{
  uint32_t low, high;

  __asm__ volatile("rdtsc" : "=a" (low), "=d" (high));
  return low;
}

/* In microseconds.  It wraps around, which does not matter for a difference.  */
static uint32_t uptime(void)
{
  time_value64_t t;
  int err = host_get_uptime64(mach_host_self(), &t);

  ASSERT_RET(err, "host_get_uptime64");
  return (uint32_t)t.seconds * 1000000 + (uint32_t)t.nanoseconds / 1000;
}

static uint32_t random_below(uint32_t bound)
{
  seed = seed * 1103515245 + 12345;
  return (seed >> 16) % bound;
}

static void receive_wait(uint32_t msec)
{
  mach_msg_header_t msg;
  mach_msg_return_t err;

  err = mach_msg(&msg, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof msg, silent,
                 msec, MACH_PORT_NULL);
  ASSERT(err == MACH_RCV_TIMED_OUT, "mach_msg did not time out");
}

static void gsync_timed_wait(uint32_t msec)
{
  int err = gsync_wait(mach_task_self(), (vm_offset_t)&word, 0, 0, msec,
                       GSYNC_TIMED);

  ASSERT(err == KERN_TIMEDOUT, "gsync_wait did not time out");
}

struct count
{
  int early;
  int32_t nine_in_ten;
};

/* In ascending order.  */
static void sort(int32_t *v, int n)
{
  for (int i = 1; i < n; i++)
    {
      int32_t x = v[i];
      int j;

      for (j = i; j > 0 && v[j - 1] > x; j--)
        v[j] = v[j - 1];
      v[j] = x;
    }
}

static struct count waits(const char *what, void (*wait)(uint32_t))
{
  struct count n = { 0, 0 };
  int late = 0;

  for (int i = 0; i < ROUNDS; i++)
    {
      uint32_t msec, start, delay;
      int32_t over;

      /* Nothing to do for a while, so that the clock of an idle machine is
         tried too.  */
      if (i % 100 == 0)
        msleep(200);

      msec = 1 + random_below(30);
      delay = random_below(1000) * (cycles_per_ms / 100);
      start = cycles();
      while (cycles() - start < delay)
        ;

      start = uptime();
      wait(msec);
      over = (int32_t)(uptime() - start) - (int32_t)(msec * 1000);
      overs[i] = over;

      /* The first few which were early or late: which wait, and where in a
         tick it began (the time since boot goes up by 10000 us a tick).  */
      n.early += over < 0;
      late += over > LATE_USEC;
      if ((over < 0 && n.early <= 5) || (over > LATE_USEC && late <= 10))
        printf("%s: wait of %d ms begun %d us after a tick ended %d us %s\n",
               what, msec, start % 10000, over < 0 ? -over : over,
               over < 0 ? "too early" : "over its time");
    }
  sort(overs, ROUNDS);
  n.nine_in_ten = overs[ROUNDS * 9 / 10];
  /* The count of the late ones is only for the reader of the log.  The
     figures over the time are below zero where that many waits ended early,
     and the printf of the tests takes a long for %d.  */
  printf("%d waits of 1 to 30 ms in %s: %d too short, by up to %d us; "
         "over: half within %ld us, 9 in 10 within %ld us, all within %ld us; "
         "%d over %d us\n",
         ROUNDS, what, n.early, overs[0] < 0 ? -overs[0] : 0,
         (long) overs[ROUNDS / 2], (long) n.nine_in_ten,
         (long) overs[ROUNDS - 1], late, LATE_USEC);
  return n;
}

int main(int argc, char *argv[], int envc, char *envp[])
{
  uint32_t start = uptime(), start_cycles = cycles();
  struct count message, gsync;

  /* Only for the length of the delays, it need not be exact.  */
  msleep(100);
  cycles_per_ms = (cycles() - start_cycles) / ((uptime() - start) / 1000);

  silent = mach_reply_port();
  message = waits("mach_msg", receive_wait);
  gsync = waits("gsync_wait", gsync_timed_wait);

  ASSERT(message.early == 0 && gsync.early == 0,
         "a wait ended before its time");
  /* A single wait may be late where the host of a virtual machine holds it
     up, and on a busy one a few in a hundred are.  */
  ASSERT(message.nine_in_ten <= NINE_IN_TEN_USEC
         && gsync.nine_in_ten <= NINE_IN_TEN_USEC,
         "waits ended more than a tick after their time");
  return 0;
}
