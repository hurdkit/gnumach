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
 * Neither the time since boot nor the wall clock goes back while nobody sets
 * it, also as seen from a processor which reads it while the one which keeps
 * it handles a clock interrupt.  Run with all processors in the default set.
 * Timeouts which expire at every tick make that interrupt longer.
 *
 * At the end one thread reads alone, so that the other processor may stop its
 * tick between the timeouts.
 */

#include <syscalls.h>
#include <testlib.h>

#include <mach/std_types.h>
#include <mach/mach_types.h>

#include <mach.user.h>
#include <mach_host.user.h>

#define SECONDS 10
/* Every reading is an RPC, and the test programs' MIG support takes a new
   reply port for each and never gives it back.  This bounds the memory.  */
#define READS 250000	/* of each clock by each reader */
#define SLEEPERS 4
#define READERS 2
#define LONE_READERS 6	/* one after the other, on whichever processor */
#define CLOCKS 2

static const char *const names[CLOCKS] = { "the time since boot",
                                           "the wall clock" };

static volatile int done;
static volatile unsigned int back[CLOCKS], worst_usec[CLOCKS], reads,
  readers_done;

static uint64_t read_clock(int wall)
{
  time_value64_t t;
  int err = wall ? host_get_time64(mach_host_self(), &t)
                 : host_get_uptime64(mach_host_self(), &t);

  ASSERT_RET(err, "reading the clock");
  return (uint64_t)t.seconds * 1000000 + (uint32_t)t.nanoseconds / 1000;
}

static void sleeper(void *arg)
{
  /* One port for all the waits: msleep() takes a new one each time.  */
  mach_port_t port = mach_reply_port();

  while (!done)
    mach_msg(NULL, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, 0, port, 1,
             MACH_PORT_NULL);
  thread_terminate(mach_thread_self());
}

static void reader(void *arg)
{
  int most = (int)(long)arg;
  uint64_t last[CLOCKS], end;

  for (int c = 0; c < CLOCKS; c++)
    last[c] = read_clock(c);
  end = last[0] + SECONDS * 1000000ULL;

  for (int n = 0; n < most && last[0] < end; n++)
    for (int c = 0; c < CLOCKS; c++)
      {
        uint64_t now = read_clock(c);

        if (now < last[c])
          {
            __atomic_add_fetch(&back[c], 1, __ATOMIC_SEQ_CST);
            if (last[c] - now > worst_usec[c])
              worst_usec[c] = last[c] - now;
          }
        last[c] = now;
        __atomic_add_fetch(&reads, 1, __ATOMIC_RELAXED);
      }
  __atomic_add_fetch(&readers_done, 1, __ATOMIC_SEQ_CST);
  thread_terminate(mach_thread_self());
}

int main(int argc, char *argv[], int envc, char *envp[])
{
  int i;

  for (i = 0; i < SLEEPERS; i++)
    test_thread_start(mach_task_self(), sleeper, NULL);
  for (i = 0; i < READERS; i++)
    test_thread_start(mach_task_self(), reader, (void *)(long)READS);
  while (readers_done < READERS)
    msleep(100);

  for (i = 0; i < LONE_READERS; i++)
    {
      test_thread_start(mach_task_self(), reader,
                        (void *)(long)(READS / LONE_READERS));
      while (readers_done < READERS + i + 1)
        msleep(100);
    }
  done = 1;

  for (i = 0; i < CLOCKS; i++)
    printf("%s went back %u times, by up to %u us\n", names[i], back[i],
           worst_usec[i]);
  printf("%u reads of the two clocks\n", reads);
  ASSERT(back[0] == 0 && back[1] == 0, "a clock went back");
  return 0;
}
