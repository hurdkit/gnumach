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
 * along with the program ; if you want to write to the Free Software
 * Foundation, Inc., 675 Mass Ave, Cambridge, MA 02139, USA.
 */

/*
 * A timeout of a thread can outlive the thread.
 *
 * A thread named "retire" waits for a message with a time limit of one tick,
 * again and again.  From the other processor it is woken by a message and
 * ended at about the time its wait would end by its time limit, and at once
 * a new thread is made which waits for a minute.  The timeout of the old wait
 * must not end the wait of the new thread.
 *
 * The window of the race is very short.  It can be held open with gdb on
 * QEMU's stub, which stops the processor in thread_timeout when the thread
 * is "retire" for two seconds.
 */

#include <syscalls.h>
#include <testlib.h>

#include <mach/message.h>
#include <mach/mach_types.h>

#include <mach.user.h>
#include <mach_host.user.h>
#include <mach_port.user.h>
#include <gnumach.user.h>

#define TICK_MS		10	/* a time limit of one tick */
#define LONG_MS		60000	/* the wait which must not end */
#define LOOK_MS		3000	/* how long the test waits before it looks */
#define ROUNDS		5
#define MAX_US		20000	/* the playing time of one round */

struct waiter {
  thread_t thread;
  mach_port_t port;
  volatile unsigned int started;
  volatile unsigned int woken;	/* messages received */
  volatile unsigned int timed_out; /* waits ended by their time */
  volatile unsigned int done;
  volatile int result;		/* of the long wait */
};

static uint64_t cycles_per_us;

/* In microseconds.  */
static uint64_t uptime(void)
{
  time_value64_t t;
  int err = host_get_uptime64(mach_host_self(), &t);

  ASSERT_RET(err, "host_get_uptime64");
  return (uint64_t)t.seconds * 1000000 + (uint64_t)t.nanoseconds / 1000;
}

/* Not with uptime(): each call of the kernel leaves a reply port behind.  */
static void spin(uint32_t us)
{
  uint64_t start = __builtin_ia32_rdtsc();

  while (__builtin_ia32_rdtsc() - start < us * cycles_per_us)
    __builtin_ia32_pause();
}

static void find_cycles_per_us(void)
{
  uint64_t start = uptime(), cycles = __builtin_ia32_rdtsc();

  msleep(100);
  cycles_per_us = (__builtin_ia32_rdtsc() - cycles) / (uptime() - start);
}

static int send_message(mach_port_t port)
{
  mach_msg_header_t msg = {
    .msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, 0),
    .msgh_size = sizeof msg,
    .msgh_remote_port = port,
  };

  return mach_msg(&msg, MACH_SEND_MSG, sizeof msg, 0, MACH_PORT_NULL, 0,
                  MACH_PORT_NULL);
}

/* A wait for a message; MACH_RCV_TIMED_OUT when its time limit ended it.  */
static int receive(mach_port_t port, uint32_t msec)
{
  mach_msg_header_t msg;
  int err = mach_msg(&msg, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof msg,
                     port, msec, MACH_PORT_NULL);

  if (err == MACH_MSG_SUCCESS)
    mach_msg_destroy(&msg);
  return err;
}

static void retire(void *arg)
{
  struct waiter *w = arg;
  kernel_debug_name_t name = "retire";
  int err = thread_set_name(mach_thread_self(), name);

  ASSERT_RET(err, "thread_set_name");
  w->started = 1;
  while (1) {
    err = receive(w->port, TICK_MS);
    if (err == MACH_MSG_SUCCESS) {
      w->woken++;
      continue;
    }
    ASSERT(err == MACH_RCV_TIMED_OUT, "mach_msg receive");
    w->timed_out++;
  }
}

static void long_wait(void *arg)
{
  struct waiter *w = arg;
  kernel_debug_name_t name = "long";
  int err = thread_set_name(mach_thread_self(), name);

  ASSERT_RET(err, "thread_set_name");
  w->started = 1;
  w->result = receive(w->port, LONG_MS);
  w->done = 1;
}

static void terminate(struct waiter *w)
{
  int err = thread_terminate(w->thread);

  ASSERT_RET(err, "thread_terminate");
  err = mach_port_deallocate(mach_task_self(), w->thread);
  ASSERT_RET(err, "mach_port_deallocate");
}

int main(int argc, char *argv[], int envc, char *envp[])
{
  host_basic_info_data_t hbi;
  mach_msg_type_number_t count = HOST_BASIC_INFO_COUNT;
  processor_set_name_array_t sets = 0;
  mach_msg_type_number_t nsets = 0;
  mach_port_t assigned = MACH_PORT_NULL, other = MACH_PORT_NULL;
  unsigned int random = 12345;
  int err;

  err = host_info(mach_host_self(), HOST_BASIC_INFO, (host_info_t)&hbi, &count);
  ASSERT_RET(err, "host_info");
  if (hbi.avail_cpus < 2) {
    printf("timeout-thread-end: one processor only, nothing to race with\n");
    return 0;
  }
  find_cycles_per_us();

  err = task_get_assignment(mach_task_self(), &assigned);
  ASSERT_RET(err, "task_get_assignment");
  err = host_processor_sets(mach_host_self(), &sets, &nsets);
  ASSERT_RET(err, "host_processor_sets");
  for (mach_msg_type_number_t i = 0; i < nsets; i++)
    if (sets[i] != assigned) {
      err = host_processor_set_priv(host_priv(), sets[i], &other);
      ASSERT_RET(err, "host_processor_set_priv");
      break;
    }
  ASSERT(other != MACH_PORT_NULL, "no processor set beside the default one");
  /* The task, and so the threads which the test plays with and the ones it
     makes, runs on the processor which does not take the clock interrupt:
     they can go on while that one is held in thread_timeout.  */
  err = task_assign(mach_task_self(), other, TRUE);
  ASSERT_RET(err, "task_assign");

  for (unsigned int round = 1; round <= ROUNDS; round++) {
    struct waiter old = { 0 }, young = { 0 };
    unsigned int before;

    /* The thread whose wait the time limit ends, or would end.  */
    old.port = mach_reply_port();
    old.thread = test_thread_start(mach_task_self(), retire, &old);
    while (!old.started)
      msleep(1);

    random = random * 1103515245 + 12345;
    spin(1000 + (random >> 16) % MAX_US);
    err = send_message(old.port);
    ASSERT(err == MACH_MSG_SUCCESS, "mach_msg send");

    before = old.woken;
    while (old.woken == before)
      msleep(1);
    random = random * 1103515245 + 12345;
    spin((random >> 16) % (2 * TICK_MS * 1000) / 4 + 1);
    terminate(&old);

    /* At once a thread which waits much longer than the time limit.  */
    young.port = mach_reply_port();
    young.thread = test_thread_start(mach_task_self(), long_wait, &young);
    while (!young.started)
      msleep(1);

    msleep(LOOK_MS);
    if (young.done)
      printf("timeout-thread-end: round %u: the wait ended early with %s\n",
             round, e2s(young.result));
    ASSERT(!young.done, "the wait of the new thread ended early");
    terminate(&young);
    err = mach_port_mod_refs(mach_task_self(), young.port,
                             MACH_PORT_RIGHT_RECEIVE, -1);
    ASSERT_RET(err, "mach_port_mod_refs");
    err = mach_port_mod_refs(mach_task_self(), old.port,
                             MACH_PORT_RIGHT_RECEIVE, -1);
    ASSERT_RET(err, "mach_port_mod_refs");
  }

  printf("timeout-thread-end: %u rounds, the long waits ended as they should\n",
         ROUNDS);
  return 0;
}
