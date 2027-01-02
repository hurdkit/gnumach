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
 * Two threads on two processors take turns.  Each round wakes up both
 * processors once, after a pause in which the other one has nothing to do and
 * is about to halt, halts or has halted.  How long is a round, and does a
 * wake-up get lost?  Then the thread waits for the next interrupt, for
 * milliseconds.
 */

#include <syscalls.h>
#include <testlib.h>

#include <mach/message.h>
#include <mach/mach_types.h>

#include <mach.user.h>
#include <mach_host.user.h>
#include <mach_port.user.h>

static mach_port_t ping, pong;
static volatile uint32_t pause_us, partner_pause_us;
static uint64_t cycles_per_us;

/* When the last message was sent, and how long the partner's one was on its
   way.  Only one of the two threads has a message to send at a time.  */
static volatile uint64_t sent;
static volatile int64_t partner_waited;

static uint64_t uptime(void)
{
  time_value64_t t;
  int err = host_get_uptime64(mach_host_self(), &t);

  ASSERT_RET(err, "host_get_uptime64");
  return (uint64_t)t.seconds * 1000000000ULL + (uint64_t)t.nanoseconds;
}

/* Returns how many cycles the message received was on its way.  */
static int64_t turn(mach_port_t to, mach_port_t from)
{
  mach_msg_header_t msg = {
    .msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, 0),
    .msgh_size = sizeof msg,
    .msgh_remote_port = to,
  };
  int err;

  sent = __builtin_ia32_rdtsc();
  err = mach_msg(&msg, MACH_SEND_MSG | MACH_RCV_MSG, sizeof msg, sizeof msg,
                 from, 0, MACH_PORT_NULL);
  ASSERT_RET(err, "mach_msg");
  return __builtin_ia32_rdtsc() - sent;
}

/* Not with uptime(): each call of the kernel leaves a reply port behind.  */
static void spin(uint32_t us)
{
  uint64_t start = __builtin_ia32_rdtsc();

  while (__builtin_ia32_rdtsc() - start < us * cycles_per_us)
    __builtin_ia32_pause();
}

static void partner(void *arg)
{
  mach_msg_header_t msg;
  int err = mach_msg(&msg, MACH_RCV_MSG, 0, sizeof msg, ping, 0, MACH_PORT_NULL);

  ASSERT_RET(err, "first mach_msg");
  while (1) {
    spin(partner_pause_us);
    partner_waited = turn(pong, ping);
  }
}

static uint32_t pause_below(uint32_t limit_us)
{
  static uint32_t random = 12345;

  random = random * 1103515245 + 12345;
  return (random >> 8) % limit_us;
}

/* With pauses of PAUSE microseconds, or of any length below that.  Returns in
   how many rounds one of the two messages was on its way for over 2 ms.  */
static unsigned int take_turns(const char *where, uint32_t pause, int random,
                               unsigned int rounds)
{
  uint64_t all = 0, longest = 0;
  unsigned int late = 0;

  for (unsigned int i = 0; i < rounds; i++) {
    int64_t late_after = 2000 * cycles_per_us;
    uint64_t start, taken;
    int64_t waited;

    pause_us = random ? pause_below(pause) : pause;
    partner_pause_us = random ? pause_below(pause) : pause;
    start = __builtin_ia32_rdtsc();
    spin(pause_us);
    waited = turn(ping, pong);
    taken = __builtin_ia32_rdtsc() - start
            - (pause_us + partner_pause_us) * cycles_per_us;
    all += taken;
    if (taken > longest)
      longest = taken;
    late += waited > late_after || partner_waited > late_after;
  }
  printf("two-cpus: %s, pauses %s %4u us: %6u ns a round beside them,"
         " the longest %u us, %u of %u with a wake-up after 2 ms\n",
         where, random ? "below" : "of", pause,
         (unsigned int)(all * 1000 / rounds / cycles_per_us),
         (unsigned int)(longest / cycles_per_us), late, rounds);
  return late;
}

/* Return a set with processors other than the default one, if any.  */
static mach_port_t find_other_set(void)
{
  processor_set_name_t default_set;
  processor_set_name_array_t sets;
  mach_msg_type_number_t nsets;
  int err;

  err = processor_set_default(mach_host_self(), &default_set);
  ASSERT_RET(err, "processor_set_default");
  err = host_processor_sets(mach_host_self(), &sets, &nsets);
  ASSERT_RET(err, "host_processor_sets");

  for (mach_msg_type_number_t i = 0; i < nsets; i++) {
    processor_set_basic_info_data_t info;
    mach_msg_type_number_t count = PROCESSOR_SET_BASIC_INFO_COUNT;
    mach_port_t owner, set;

    if (sets[i] == default_set)
      continue;

    err = processor_set_info(sets[i], PROCESSOR_SET_BASIC_INFO, &owner,
                             (processor_set_info_t)&info, &count);
    ASSERT_RET(err, "processor_set_info");
    if (info.processor_count == 0)
      continue;

    err = host_processor_set_priv(host_priv(), sets[i], &set);
    ASSERT_RET(err, "host_processor_set_priv");
    return set;
  }

  /* A kernel for several processors has a second set, but on a machine with
     one processor none is in it.  */
  return MACH_PORT_NULL;
}

int main(int argc, char *argv[], int envc, char *envp[])
{
  static const struct {
    uint32_t pause;
    unsigned int rounds;
  } rows[] = {
    { 0, 20000 }, { 5, 20000 }, { 20, 10000 }, { 50, 5000 }, { 100, 5000 },
    { 1000, 1000 }, { 5000, 200 },
  };
  mach_port_t control;
  thread_t thread;
  int err;

  {
    uint64_t start = uptime(), cycles = __builtin_ia32_rdtsc();

    msleep(100);
    cycles = __builtin_ia32_rdtsc() - cycles;
    cycles_per_us = cycles * 1000 / (uptime() - start);
    printf("two-cpus: %u cycles a microsecond\n", (unsigned int)cycles_per_us);
  }

  ping = mach_reply_port();
  pong = mach_reply_port();
  thread = test_thread_start(mach_task_self(), partner, 0);

  control = find_other_set();
  if (control == MACH_PORT_NULL)
    printf("two-cpus: no set with a processor beside the default one, the"
           " rows on two processors are left out\n");

  for (int apart = 0; apart < 2; apart++) {
    if (apart) {
      if (control == MACH_PORT_NULL)
        break;
      err = thread_assign(thread, control);
      ASSERT_RET(err, "thread_assign");

      /* An idle processor halts before a pause of two milliseconds ends.  If
         the wake-ups after it get lost, nearly all of them are late, and the
         rounds below would take minutes.  A busy machine below makes some late
         too, but not half of them each time.  */
      for (int try = 0; take_turns("two processors", 2000, 0, 200) > 100; try++)
        ASSERT(try < 2, "wake-ups got lost");
    }
    for (unsigned int i = 0; i < sizeof rows / sizeof rows[0]; i++)
      take_turns(apart ? "two processors" : "one processor ", rows[i].pause, 0,
                 rows[i].rounds);
  }
  if (control != MACH_PORT_NULL)
    take_turns("two processors", 200, 1, 20000);
  return 0;
}
