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
 * A timed gsync_wait must not end before its time.  The kernel counts the time
 * in clock ticks, so a wait ends on a tick.  Each wait here starts after a delay
 * of another length; without it all of them would start just after a tick.
 *
 * The time is that of the kernel, which knows how much of the current tick has
 * passed.  Another clock would not do: on a virtual machine which stood still for
 * a moment, the ticks come faster afterwards.
 */

#include <syscalls.h>
#include <testlib.h>

#include <mach/std_types.h>
#include <mach/mach_types.h>

#include <mach.user.h>
#include <mach_host.user.h>
#include <gnumach.user.h>

#ifndef GSYNC_TIMED
# define GSYNC_TIMED       0x04
#endif

static uint32_t word;
static uint32_t cycles_per_ms;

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

static uint32_t timed_wait(uint32_t msec)
{
  uint32_t start = uptime();
  int err = gsync_wait(mach_task_self(), (vm_offset_t)&word, 0, 0, msec,
                       GSYNC_TIMED);

  ASSERT(err == KERN_TIMEDOUT, "gsync_wait did not time out");
  return uptime() - start;
}

static int count_early(uint32_t msec, int rounds)
{
  uint32_t shortest = -1, longest = 0;
  int early = 0;

  for (int i = 0; i < rounds; i++)
    {
      uint32_t start = cycles(), usec;

      /* 0 to 20 ms, two ticks.  */
      while (cycles() - start < i % 40 * (cycles_per_ms / 2))
        ;
      usec = timed_wait(msec);
      if (usec < shortest)
        shortest = usec;
      if (usec > longest)
        longest = usec;
      if (usec < msec * 1000)
        early++;
    }
  printf("%d waits of %d ms: %d to %d us, %d too short\n",
         rounds, msec, shortest, longest, early);
  return early;
}

int main(int argc, char *argv[], int envc, char *envp[])
{
  uint32_t start = uptime(), start_cycles = cycles(), shortest = -1;
  int early = 0;

  /* Only for the length of the delays, it need not be exact.  */
  msleep(100);
  cycles_per_ms = (cycles() - start_cycles) / ((uptime() - start) / 1000);

  early += count_early(10, 200);
  early += count_early(20, 200);
  early += count_early(50, 200);
  early += count_early(120, 50);
  ASSERT(early == 0, "gsync_wait ended before its time");

  /* No time at all: only a look at the word.  */
  for (int i = 0; i < 10; i++)
    {
      uint32_t usec = timed_wait(0);

      if (usec < shortest)
        shortest = usec;
    }
  printf("10 waits of 0 ms: the shortest %d us\n", shortest);
  ASSERT(shortest < 1000, "gsync_wait of 0 ms slept");
  return 0;
}
