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
 * Threads of one task ask for the task's own port again and again while
 * others give the task port names and take them away.  The machine has to
 * keep running, so main says every so often how far the threads are.
 *
 * With THREAD_CASE (test-self-port-thread) the threads ask for their own
 * thread port, and yet others list the threads of the task, which looks at
 * the port of each thread.
 */

#include <syscalls.h>
#include <testlib.h>

#include <mach/mach_types.h>
#include <mach/message.h>
#include <mach/mig_support.h>
#include <mach/vm_param.h>

#ifdef THREAD_CASE
/* The stubs of the testlib make a new reply port for each call and keep it.
   That is too much for all the calls here.  These use the thread's own.  */
static mach_port_t own_reply_port(void);
# define mig_external static __attribute__((unused))
# define mig_get_reply_port own_reply_port
# include <mach.user.c>
# undef mig_get_reply_port
# undef mig_external
# define ASKERS		4
# define LISTERS	3
#else
# include <mach.user.h>
# define ASKERS		6
# define LISTERS	0
#endif
#include <mach_host.user.h>

#define CHANGERS	2
#define THREADS		(ASKERS + LISTERS + CHANGERS)
#define ROUNDS		50
#define ROUND_MS	200

static volatile int stop;
static volatile unsigned int ended;
static volatile unsigned int done[THREADS];
/* The port of the task, asked for once, for the threads which only need it.  */
static mach_port_t task_port;

static void end(void)
{
  __atomic_add_fetch(&ended, 1, __ATOMIC_SEQ_CST);
  thread_terminate(mach_thread_self());
  FAILURE("thread_terminate");
}

static void asker(void *arg)
{
  volatile unsigned int *count = arg;

  while (!stop) {
#ifdef THREAD_CASE
    mach_thread_self();
#else
    mach_task_self();
#endif
    ++*count;
  }
  end();
}

#ifdef THREAD_CASE
static vm_address_t stacks[LISTERS];
static mach_port_t reply_ports[LISTERS];

static mach_port_t own_reply_port(void)
{
  vm_address_t here = (vm_address_t)__builtin_frame_address(0);

  for (int i = 0; i < LISTERS; i++)
    if (stacks[i] != 0 && stacks[i] - here < 12 * vm_page_size)
      return reply_ports[i];
  return mach_reply_port();
}

static void lister(void *arg)
{
  volatile unsigned int *count = arg;
  int number = count - &done[ASKERS];
  thread_array_t list;
  mach_msg_type_number_t n;
  int err;

  reply_ports[number] = mach_reply_port();
  stacks[number] = (vm_address_t)__builtin_frame_address(0);
  while (!stop) {
    err = task_threads(task_port, &list, &n);
    ASSERT_RET(err, "task_threads");
    for (mach_msg_type_number_t i = 0; i < n; i++)
      syscall_mach_port_deallocate(task_port, list[i]);
    syscall_vm_deallocate(task_port, (vm_address_t)list, n * sizeof *list);
    ++*count;
  }
  end();
}
#endif

static void changer(void *arg)
{
  volatile unsigned int *count = arg;
  mach_port_t name;
  int err;

  while (!stop) {
    err = syscall_mach_port_allocate(task_port, MACH_PORT_RIGHT_DEAD_NAME,
                                     &name);
    ASSERT_RET(err, "syscall_mach_port_allocate");
    err = syscall_mach_port_deallocate(task_port, name);
    ASSERT_RET(err, "syscall_mach_port_deallocate");
    ++*count;
  }
  end();
}

/* Where there is a second processor set, move THREAD to it, so that the
   threads run on more than one processor.  */
static void use_other_processors(thread_t thread)
{
  processor_set_name_array_t psets = 0;
  mach_msg_type_number_t npsets = 0;
  mach_port_t assigned = MACH_PORT_NULL, control = MACH_PORT_NULL;
  host_basic_info_data_t info;
  mach_msg_type_number_t count = HOST_BASIC_INFO_COUNT;
  int err;

  err = host_info(mach_host_self(), HOST_BASIC_INFO, (host_info_t)&info,
                  &count);
  ASSERT_RET(err, "host_info");
  if (info.avail_cpus < 2)
    return;
  err = task_get_assignment(mach_task_self(), &assigned);
  ASSERT_RET(err, "task_get_assignment");
  err = host_processor_sets(mach_host_self(), &psets, &npsets);
  ASSERT_RET(err, "host_processor_sets");
  for (mach_msg_type_number_t i = 0; i < npsets; i++) {
    if (psets[i] == assigned)
      continue;
    err = host_processor_set_priv(host_priv(), psets[i], &control);
    ASSERT_RET(err, "host_processor_set_priv");
    err = thread_assign(thread, control);
    ASSERT_RET(err, "thread_assign");
    return;
  }
}

static unsigned long total(int first, int count)
{
  unsigned long sum = 0;

  for (int i = first; i < first + count; i++)
    sum += done[i];
  return sum;
}

static void say(int round)
{
  printf("self port: round %d, asked %lu, listed %lu, changed %lu\n", round,
         total(0, ASKERS), total(ASKERS, LISTERS),
         total(ASKERS + LISTERS, CHANGERS));
}

int main(int argc, char *argv[], int envc, char *envp[])
{
  int round;

  task_port = mach_task_self();
  for (int i = 0; i < THREADS; i++) {
    void (*run)(void *) = i < ASKERS ? asker : changer;
#ifdef THREAD_CASE
    if (i >= ASKERS && i < ASKERS + LISTERS)
      run = lister;
#endif
    thread_t thread = test_thread_start(task_port, run, (void *)&done[i]);
    if (i % 2)
      use_other_processors(thread);
  }

  for (round = 0; round < ROUNDS; round++) {
    msleep(ROUND_MS);
    if (round % 5 == 0)
      say(round);
  }

  stop = 1;
  for (round = 0; round < ROUNDS && ended < THREADS; round++)
    msleep(ROUND_MS);
  say(round);
  printf("self port, the threads end: %s\n",
         ended == THREADS ? "right" : "WRONG");
  ASSERT(ended == THREADS, "threads are stuck");
  printf("self port, the machine keeps running: right\n");
  return 0;
}
