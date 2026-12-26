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
 * The time since boot does not jump ahead.  Where the high precision clock is
 * a counter which the kernel widens itself, a reader which is overtaken by
 * another one (a clock interrupt, or another processor) must not take the
 * other's later reading for a whole round of the counter: with QEMU's HPET
 * 43 seconds.  A kernel which stops the tick while idle takes the time which
 * it skipped from this clock, and keeps the jump.  The threads here read the
 * time for a random while, mostly long enough for a tick to fall into it,
 * and then sleep.
 */

#include <syscalls.h>
#include <testlib.h>

#include <mach/std_types.h>
#include <mach/mach_types.h>

#include <mach.user.h>
#include <mach_host.user.h>

#define THREADS 2
#define ROUNDS 500
/* Every reading is an RPC, and the test programs' MIG support takes a new
   reply port for each and never gives it back.  This bounds the memory.  */
#define READS 500000	/* by each thread */

static volatile unsigned int jumps, back, readings, finished;
/* When the last jump was seen, in seconds, so that the threads count each
   one once.  */
static volatile uint32_t seen;

static uint64_t uptime(void)
{
  time_value64_t t;
  int err = host_get_uptime64(mach_host_self(), &t);

  ASSERT_RET(err, "host_get_uptime64");
  return (uint64_t)t.seconds * 1000000 + (uint32_t)t.nanoseconds / 1000;
}

static void reader(void *arg)
{
  uint32_t seed = 1 + (uint32_t)(uintptr_t)arg;
  /* One port for all the waits: msleep() takes a new one each time.  */
  mach_port_t port = mach_reply_port();
  uint64_t last = uptime();
  unsigned int n = 0;

  for (int i = 0; i < ROUNDS && n < READS; i++)
    {
      uint64_t start = last, now;
      uint32_t spin;

      seed = seed * 1103515245 + 12345;
      spin = (seed >> 16) % 20000;	/* microseconds */
      do
        {
          now = uptime();
          n++;
          if (now < last)
            {
              /* Steps back of less than a tick are what test-clock-order
                 is about.  Note them, they do not fail this test.  */
              if (__atomic_add_fetch(&back, 1, __ATOMIC_SEQ_CST) <= 5)
                printf("a reading %u us before the one before\n",
                       (uint32_t)(last - now));
              start = now;
            }
          else if (now - last > 10000000)
            {
              uint32_t sec = now / 1000000;
              int32_t since = sec - __atomic_exchange_n(&seen, sec,
                                                        __ATOMIC_SEQ_CST);

              if (since > 10 || since < -10)
                if (__atomic_add_fetch(&jumps, 1, __ATOMIC_SEQ_CST) <= 5)
                  printf("a reading %u ms after the one before\n",
                         (uint32_t)((now - last) / 1000));
              start = now;
            }
          last = now;
        }
      while (now - start < spin && n < READS);
      mach_msg(NULL, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, 0, port,
               1 + spin % 3, MACH_PORT_NULL);
    }
  __atomic_add_fetch(&readings, n, __ATOMIC_SEQ_CST);
  __atomic_add_fetch(&finished, 1, __ATOMIC_SEQ_CST);
  thread_terminate(mach_thread_self());
}

int main(int argc, char *argv[], int envc, char *envp[])
{
  for (int i = 0; i < THREADS; i++)
    test_thread_start(mach_task_self(), reader, (void *)(uintptr_t)i);

  while (finished < THREADS)
    msleep(100);

  printf("%u jumps of more than 10 s and %u steps back in %u readings\n",
         jumps, back, readings);
  ASSERT(jumps == 0, "the time since boot jumped ahead");
  return 0;
}
