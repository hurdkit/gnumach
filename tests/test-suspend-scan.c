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
 * Suspend threads while the scheduler's scan has them off the run queues.
 *
 * Every other second the scan (do_thread_scan) looks for runnable threads which
 * have not run for a while, takes up to 16 of them off their run queue and then
 * puts them back with a new priority.  A thread_suspend which comes in between
 * has to return, and the thread has to run again once it is resumed.
 *
 * Here many threads wait for a processor which another thread never gives up.
 * That one watches for the scan and then suspends the waiting threads near the
 * place where the scan is.  It finds out with the usage of a waiting thread:
 * that changes when the thread runs or when the scan finds it, and this one is
 * the first in the queue.
 *
 * With more than two processors several threads suspend others at the same time.
 * When one of them blocks and no kernel stack is free, the next thread in the queue
 * leaves it to wait for a stack, and another one may suspend it just then.
 */

#include <syscalls.h>
#include <testlib.h>

#include <mach/mach_types.h>
#include <mach/mig_errors.h>
#include <mach/policy.h>
#include <mach/processor_info.h>
#include <mach/thread_info.h>

#include <mach.user.h>
#include <mach_host.user.h>

#define WAITING		512	/* threads which wait for a processor */
#define MAX_PROCESSORS	16	/* threads which suspend them, at most */
#define RUN_SECONDS	40
#define HANG_SECONDS	10
#define MIN_ROUNDS	5

/* Fixed priorities, best first.  A task from the boot script cannot have better
   ones than 25.  */
#define PRI_PROBE_RUNS	26
#define PRI_SUSPENDER	30
#define PRI_PROBE	40
#define PRI_WAITING	50

static thread_t waiting[WAITING];
static thread_t probe;
static unsigned int nsuspenders;

static volatile unsigned int progress[MAX_PROCESSORS];
static volatile unsigned int rounds[MAX_PROCESSORS];
static volatile int suspending[MAX_PROCESSORS];
static volatile int spinning[WAITING + 1];

/* Where to begin after the scan has done its first threads, and which threads
   to take from there.  It is not known how fast the scan is compared to
   thread_suspend, so either lets the other pass at various speeds.  */
static const struct
{
  unsigned int first, step;
} sweeps[] = {
  { WAITING / 2, 1 },
  { 16, 16 },
  { WAITING / 4, 4 },
  { 16, 32 },
  { WAITING / 2, 2 },
  { 16, 8 },
  { 8, 64 },
};
#define NSWEEPS		(sizeof(sweeps) / sizeof(sweeps[0]))

/*
 * The calls which are made very often.  The stubs of the test library take a
 * new reply port for every call, and nothing ever frees it.
 */

static void fill_header(mach_msg_header_t *head, mach_port_t reply,
                        thread_t thread, mach_msg_id_t id)
{
  head->msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,
                                   MACH_MSG_TYPE_MAKE_SEND_ONCE);
  head->msgh_remote_port = thread;
  head->msgh_local_port = reply;
  head->msgh_seqno = 0;
  head->msgh_id = id;
}

static void simple_call(mach_port_t reply, thread_t thread, mach_msg_id_t id,
                        const char *name)
{
  mig_reply_header_t message;
  int err;

  fill_header(&message.Head, reply, thread, id);
  message.Head.msgh_size = sizeof(message.Head);
  err = mach_msg(&message.Head, MACH_SEND_MSG|MACH_RCV_MSG,
                 sizeof(message.Head), sizeof(message), reply,
                 MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
  ASSERT_RET(err, name);
  ASSERT_RET(message.RetCode, name);
}

static void suspend(unsigned int self, mach_port_t reply, int i)
{
  suspending[self] = i;
  simple_call(reply, waiting[i], MIG_RPC_REQUEST_ID_THREAD_SUSPEND,
              "thread_suspend");
  suspending[self] = -1;
  progress[self]++;
}

static void resume(unsigned int self, mach_port_t reply, int i)
{
  simple_call(reply, waiting[i], MIG_RPC_REQUEST_ID_THREAD_RESUME,
              "thread_resume");
  progress[self]++;
}

static int usage_of_probe(mach_port_t reply)
{
  static const mach_msg_type_t integer = {
    .msgt_name = MACH_MSG_TYPE_INTEGER_32,
    .msgt_size = 32,
    .msgt_number = 1,
    .msgt_inline = TRUE,
  };
  union
  {
    struct
    {
      mach_msg_header_t head;
      mach_msg_type_t flavor_type;
      int flavor;
      mach_msg_type_t count_type;
      mach_msg_type_number_t count;
    } in;
    struct
    {
      mig_reply_header_t head;
      mach_msg_type_t info_type;
      struct thread_basic_info info;
    } out;
  } message;
  int err;

  fill_header(&message.in.head, reply, probe, MIG_RPC_REQUEST_ID_THREAD_INFO);
  message.in.head.msgh_size = sizeof(message.in);
  message.in.flavor_type = integer;
  message.in.flavor = THREAD_BASIC_INFO;
  message.in.count_type = integer;
  message.in.count = THREAD_BASIC_INFO_COUNT;
  err = mach_msg(&message.in.head, MACH_SEND_MSG|MACH_RCV_MSG,
                 sizeof(message.in), sizeof(message.out), reply,
                 MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
  ASSERT_RET(err, "thread_info, message");
  ASSERT_RET(message.out.head.RetCode, "thread_info");
  return message.out.info.cpu_usage;
}

static void spin(void *arg)
{
  spinning[(unsigned long)arg] = 1;
  while (1)
    __asm__ volatile("pause");
}

static void suspender(void *arg)
{
  unsigned int self = (unsigned long)arg;
  mach_port_t reply = mach_reply_port();

  while (1) {
    unsigned int first, step, i;
    int usage;

    /* Have the threads in the queue in the order of their numbers, and none
       of them queued before the last scan.  */
    for (i = self; i < WAITING; i += nsuspenders) {
      suspend(self, reply, i);
      resume(self, reply, i);
    }

    usage = usage_of_probe(reply);
    while (usage_of_probe(reply) == usage)
      progress[self]++;

    first = sweeps[(rounds[self] + self) % NSWEEPS].first;
    step = sweeps[(rounds[self] + self) % NSWEEPS].step;
    for (i = first; i < WAITING; i += step)
      suspend(self, reply, i);
    for (i = first; i < WAITING; i += step)
      resume(self, reply, i);
    rounds[self]++;
  }
}

/* The first processor makes the scan.  Have the threads which are created from
   now on run on others.  Returns how many of these there are.  */
static unsigned int use_other_processors(processor_set_t *control)
{
  processor_set_name_array_t psets = 0;
  mach_msg_type_number_t npsets = 0;
  mach_port_t assigned = MACH_PORT_NULL;
  int err;

  err = task_get_assignment(mach_task_self(), &assigned);
  ASSERT_RET(err, "task_get_assignment");
  err = host_processor_sets(mach_host_self(), &psets, &npsets);
  ASSERT_RET(err, "host_processor_sets");
  for (mach_msg_type_number_t i = 0; i < npsets; i++) {
    struct processor_set_basic_info info;
    mach_msg_type_number_t count = PROCESSOR_SET_BASIC_INFO_COUNT;
    mach_port_t host;

    if (psets[i] == assigned)
      continue;
    err = processor_set_info(psets[i], PROCESSOR_SET_BASIC_INFO, &host,
                             (processor_set_info_t)&info, &count);
    ASSERT_RET(err, "processor_set_info");
    if (info.processor_count == 0)
      continue;
    err = host_processor_set_priv(host_priv(), psets[i], control);
    ASSERT_RET(err, "host_processor_set_priv");
    err = task_assign(mach_task_self(), *control, FALSE);
    ASSERT_RET(err, "task_assign");
    return info.processor_count;
  }
  return 0;
}

static void set_priority(thread_t thread, int priority)
{
  int err;

  err = thread_policy(thread, POLICY_FIXEDPRI, 10);
  ASSERT_RET(err, "thread_policy");
  err = thread_priority(thread, priority, FALSE);
  ASSERT_RET(err, "thread_priority");
}

/* A thread which does nothing but wait for a processor from now on.  Let it have
   its page faults first: one which is left on the run queue in the middle of a
   page fault is not interruptible until it runs again, thread_suspend waits for
   that, and here it never comes.  */
static thread_t start_spinning(unsigned int i, int priority)
{
  thread_t thread = test_thread_start(mach_task_self(), spin,
                                      (void *)(unsigned long)i);

  while (!spinning[i])
    msleep(1);
  set_priority(thread, priority);
  return thread;
}

static void describe_hang(unsigned int self)
{
  struct thread_basic_info info;
  mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
  int i = suspending[self], err;

  if (i < 0) {
    printf("suspend scan: no progress for %d seconds, but not in"
           " thread_suspend\n", HANG_SECONDS);
    return;
  }
  err = thread_info(waiting[i], THREAD_BASIC_INFO, (thread_info_t)&info,
                    &count);
  ASSERT_RET(err, "thread_info");
  printf("suspend scan: thread_suspend has not returned for %d seconds,"
         " round %u, thread %d, its state %d, suspended %d times\n",
         HANG_SECONDS, rounds[self], i, info.run_state, info.suspend_count);
}

int main(int argc, char *argv[], int envc, char *envp[])
{
  unsigned int last[MAX_PROCESSORS] = { 0 }, still[MAX_PROCESSORS] = { 0 };
  mach_port_t reply = mach_reply_port();
  processor_set_t control;
  int err;

  nsuspenders = use_other_processors(&control);
  if (nsuspenders == 0) {
    printf("suspend scan: one processor only, nothing to race with\n");
    return 0;
  }
  ASSERT(nsuspenders <= MAX_PROCESSORS, "too many processors");
  err = processor_set_policy_enable(control, POLICY_FIXEDPRI);
  ASSERT_RET(err, "processor_set_policy_enable");

  probe = start_spinning(WAITING, PRI_PROBE);
  for (unsigned int i = 0; i < WAITING; i++)
    waiting[i] = start_spinning(i, PRI_WAITING);
  for (unsigned int i = 0; i < nsuspenders; i++) {
    suspending[i] = -1;
    set_priority(test_thread_start(mach_task_self(), suspender,
                                   (void *)(unsigned long)i), PRI_SUSPENDER);
  }

  for (int t = 0; t < RUN_SECONDS * 10; t++) {
    msleep(100);
    for (unsigned int i = 0; i < nsuspenders; i++) {
      if (progress[i] != last[i])
        still[i] = 0;
      else if (++still[i] >= HANG_SECONDS * 10) {
        describe_hang(i);
        FAILURE("a thread which suspends others stopped making progress");
      }
      last[i] = progress[i];
    }
    /* The usage gets smaller with every scan.  Let the thread run before
       there is nothing left to see.  */
    if (usage_of_probe(reply) < 10) {
      err = thread_priority(probe, PRI_PROBE_RUNS, FALSE);
      ASSERT_RET(err, "thread_priority");
      msleep(1000);
      t += 10;
      err = thread_priority(probe, PRI_PROBE, FALSE);
      ASSERT_RET(err, "thread_priority");
    }
  }

  for (unsigned int i = 0; i < nsuspenders; i++) {
    printf("suspend scan: thread %u, %u rounds\n", i, rounds[i]);
    ASSERT(rounds[i] >= MIN_ROUNDS, "the scan was not seen often enough");
  }
  return 0;
}
