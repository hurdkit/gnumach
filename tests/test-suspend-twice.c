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

/* Suspending a thread or a task from two places at once, and resuming a
   thread while another caller waits for it to stop.

   Two threads suspend the same thread at the same moment.  Both callers must
   come back only when the thread has stopped: each looks right after its own
   return at whether the count of the target still moves.  Both then resume
   it.  Many rounds, with the two calls started at varying times.  The same
   with task_suspend on a second task whose one thread counts.  That needs
   three processors at once, the two callers and the thread which counts, so
   the test asks for the whole processor set (default_pset_cpus=100); with
   two processors it passes and can be red only with four.

   Then one thread suspends a thread in a loop while another thread resumes
   it in a loop: the caller of thread_suspend must always come back, as the
   resume takes the suspension away while it waits.  Every stage has a time
   limit, so that a kernel which does not return says so in a sentence.  */

#include <syscalls.h>
#include <testlib.h>

#include <mach/mach_types.h>
#include <mach/machine/thread_status.h>
#include <mach/memory_object.h>
#include <mach/message.h>
#include <mach/task_info.h>
#include <mach/thread_info.h>
#include <mach/thread_switch.h>
#include <mach_host.user.h>
#include <mach.user.h>
#include <mach_port.user.h>
#include <gnumach.user.h>

/* Yield to another runnable thread of the processor set.  tests/syscalls.S
   has the trap from <mach/syscall_sw.h>.  */
extern kern_return_t thread_switch (mach_port_name_t, int,
				    mach_msg_timeout_t);

#define OBJECT_INIT		2200
#define OBJECT_DATA_REQUEST	2203

#define KERNEL_CALL(call) do {					\
    kern_return_t kr_ = (call);					\
    ASSERT_RET (kr_, #call);					\
  } while (0)

#define ROUNDS		50	/* the thread case */
#define TASK_ROUNDS	25	/* the task case */
#define RACE_SUSPENDS	2000	/* the suspend and resume race */
#define SKEW		2000	/* the varying delay before a call */
#define SPINS		20000	/* how long the count is watched after a return */

/* The count of the thread of this task, and the one of the other task.  */
static volatile unsigned long count;
struct shared
{
  volatile unsigned long count;
};
static struct shared *shared;

/* Where the two callers of a case are in their round: stage 0 when they
   meet before the call, 1 when the call returned and the count was watched,
   2 when they have resumed.  Only threads of this task use these.  */
static volatile unsigned int at[3][2];
static volatile unsigned int task_at[3][2];
static volatile unsigned int moved[2];
static volatile unsigned int task_moved[2];
static volatile unsigned int thread_done, task_done;

static thread_t count_thread;
static task_t other_task;

static volatile unsigned int race_suspends, race_resumes;
static volatile int race_go, race_end;

static int failures;

/* Be a thread which counts all the time.  */
static void
counting_thread (void *arg)
{
  volatile unsigned long *c = arg;

  while (1)
    (*c)++;
}

/* Whether the count moves in the time right after a call returned.  A
   thread which has really stopped does not move it.  Look at once, before
   the other caller has had the time to stop the thread which still runs.  */
static int
count_moves (volatile unsigned long *c)
{
  unsigned long first = *c;
  int k;

  for (k = 0; k < 1000; k++)
    if (*c != first)
      return 1;
  for (k = 0; k < 3; k++)
    {
      for (volatile int i = 0; i < SPINS; i++)
	__asm__ volatile ("nop");
      if (*c != first)
	return 1;
    }
  return 0;
}

/* Wait for the other caller of the case to reach stage S of round R.
   Wait without giving up the processor, so that the two callers go on
   almost at the same moment; a caller which sleeps for its turn comes to
   its call too late to see a window which is a few microseconds wide.  */
static void
meet (volatile unsigned int stage[3][2], unsigned int s, unsigned int r,
      unsigned int self)
{
  unsigned int spins = 0;

  stage[s][self] = r;
  while (stage[s][1 - self] < r)
    {
      if (++spins == 100000)
	{
	  spins = 0;
	  thread_switch (0, SWITCH_OPTION_NONE, 0);
	}
    }
}

/* Spend a varying little while after the meeting.  */
static void
skew (unsigned int *seed)
{
  *seed = *seed * 1103515245 + 12345;
  for (volatile unsigned int i = (*seed >> 8) % SKEW; i > 0; i--)
    __asm__ volatile ("nop");
}

/* One of the two callers of thread_suspend.  */
static void
suspend_thread_twice (void *arg)
{
  unsigned int self = (unsigned int) (uintptr_t) arg;
  unsigned int seed = 7 + self;
  unsigned int moving = 0;
  unsigned int r;

  for (r = 1; r <= ROUNDS; r++)
    {
      meet (at, 0, r, self);
      skew (&seed);
      thread_suspend (count_thread);
      if (count_moves (&count))
	moving++;
      meet (at, 1, r, self);
      thread_resume (count_thread);
      meet (at, 2, r, self);
    }

  moved[self] = moving;
  __atomic_fetch_add (&thread_done, 1, __ATOMIC_SEQ_CST);
  thread_terminate (mach_thread_self ());
}

/* One of the two callers of task_suspend.  */
static void
suspend_task_twice (void *arg)
{
  unsigned int self = (unsigned int) (uintptr_t) arg;
  unsigned int seed = 11 + self;
  unsigned int moving = 0;
  unsigned int r;

  for (r = 1; r <= TASK_ROUNDS; r++)
    {
      meet (task_at, 0, r, self);
      skew (&seed);
      task_suspend (other_task);
      if (count_moves (&shared->count))
	moving++;
      meet (task_at, 1, r, self);
      task_resume (other_task);
      meet (task_at, 2, r, self);
    }

  task_moved[self] = moving;
  __atomic_fetch_add (&task_done, 1, __ATOMIC_SEQ_CST);
  thread_terminate (mach_thread_self ());
}

/* Suspend a thread in a loop while another thread resumes it.  */
static void
racer_suspend (void *arg)
{
  while (!race_go)
    msleep (1);
  while (!race_end)
    {
      thread_suspend (count_thread);
      race_suspends++;
    }
  thread_terminate (mach_thread_self ());
}

static void
racer_resume (void *arg)
{
  while (!race_go)
    msleep (1);
  while (!race_end)
    {
      thread_resume (count_thread);
      race_resumes++;
    }
  thread_terminate (mach_thread_self ());
}

/* Where there is a second processor set, move THREAD to it, so that it
   runs on another processor than the rest of the task.  */
static void
use_other_processors (thread_t thread)
{
  processor_set_name_array_t psets = 0;
  mach_msg_type_number_t npsets = 0;
  mach_port_t assigned = MACH_PORT_NULL;
  int err;

  err = task_get_assignment (mach_task_self (), &assigned);
  ASSERT_RET (err, "task_get_assignment");
  err = host_processor_sets (mach_host_self (), &psets, &npsets);
  ASSERT_RET (err, "host_processor_sets");
  for (mach_msg_type_number_t i = 0; i < npsets; i++)
    {
      mach_port_t control = MACH_PORT_NULL;

      if (psets[i] == assigned)
	continue;
      err = host_processor_set_priv (host_priv (), psets[i], &control);
      ASSERT_RET (err, "host_processor_set_priv");
      err = thread_assign (thread, control);
      ASSERT_RET (err, "thread_assign");
      return;
    }
}

/* Wait until *DONE reaches WANT, at most 20 seconds; the sum of PROG[0..N)
   must change at least every 3 seconds.  Returns 1 when it is done.  */
static int
wait_stage (volatile unsigned int *done, unsigned int want,
	    volatile unsigned int *prog, int n, const char *what)
{
  unsigned int last = 0;
  int quiet = 0;
  int i, k;

  for (i = 0; i < 2000; i++)
    {
      unsigned int sum = 0;

      msleep (10);
      if (*done >= want)
	return 1;
      for (k = 0; k < n; k++)
	sum += prog[k];
      if (sum != last)
	{
	  last = sum;
	  quiet = 0;
	}
      else if (++quiet > 300)
	{
	  printf ("%s: no progress for 3 seconds\n", what);
	  return 0;
	}
    }
  printf ("%s: not finished in 20 seconds\n", what);
  return 0;
}

/* A thread waits without a way to interrupt it for a page whose pager does not
   answer.  A second thread suspends it and must wait.  The main thread then
   resumes the first thread: the suspension is gone, so the suspender must come
   back.  A page is supplied afterwards to let the first thread finish.  */
static mach_port_t page_object;
static vm_address_t page_region;
static volatile int page_requests;
static volatile mach_port_t page_control;
static task_t wired_task;
static thread_t wired_thread;
static volatile int wired_done;
static kern_return_t wired_result;
static volatile int suspender_done;

static void *
page_next_item (char **cursor)
{
  mach_msg_type_t *type = (mach_msg_type_t *) *cursor;
  char *data = *cursor + sizeof *type;
  vm_size_t bytes = (type->msgt_size * type->msgt_number + 7) / 8;

  *cursor = data + ((bytes + sizeof (uintptr_t) - 1)
		    & ~(sizeof (uintptr_t) - 1));
  return data;
}

static void
supply_page (mach_port_t control)
{
  vm_address_t address = 0;

  KERNEL_CALL (vm_allocate (mach_task_self (), &address, vm_page_size,
			    TRUE));
  *(int *) address = 1;
  KERNEL_CALL (memory_object_data_supply (control, 0, address, vm_page_size,
					  TRUE, VM_PROT_NONE, FALSE,
					  MACH_PORT_NULL));
}

static void
page_pager (void *arg)
{
  union
  {
    mach_msg_header_t header;
    char space[256];
  } message;
  char *cursor;
  mach_port_t control;
  int page;

  while (1)
    {
      KERNEL_CALL (mach_msg (&message.header, MACH_RCV_MSG, 0,
			     sizeof message, page_object,
			     MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
      cursor = message.space + sizeof message.header;
      control = *(mach_port_t *) page_next_item (&cursor);
      if (message.header.msgh_id == OBJECT_INIT)
	KERNEL_CALL (memory_object_ready (control, FALSE,
					  MEMORY_OBJECT_COPY_DELAY));
      else if (message.header.msgh_id == OBJECT_DATA_REQUEST)
	{
	  page = *(vm_offset_t *) page_next_item (&cursor) / vm_page_size;
	  if (page != 0)
	    FAILURE ("the pager was asked for a page other than the first");
	  page_control = control;
	  page_requests++;
	}
      else
	FAILURE ("an unexpected message for the pager");
    }
}

static void
wire_page (void *arg)
{
  wired_result = vm_wire (host_priv (), wired_task, page_region,
			  vm_page_size, VM_PROT_READ);
  wired_done = 1;
  thread_terminate (mach_thread_self ());
}

static void
suspend_wired (void *arg)
{
  thread_suspend (wired_thread);
  suspender_done = 1;
  thread_terminate (mach_thread_self ());
}

static int
page_wait_stage (void)
{
  mach_port_t task = mach_task_self ();
  struct thread_basic_info info;
  mach_msg_type_number_t count;
  thread_t suspender;
  int failures = 0;
  int waits = 0;
  int i;

  KERNEL_CALL (mach_port_allocate (task, MACH_PORT_RIGHT_RECEIVE,
				   &page_object));
  KERNEL_CALL (mach_port_insert_right (task, page_object, page_object,
				       MACH_MSG_TYPE_MAKE_SEND));
  test_thread_start (task, page_pager, 0);
  KERNEL_CALL (vm_map (task, &page_region, vm_page_size, 0, TRUE,
		       page_object, 0, TRUE,
		       VM_PROT_READ | VM_PROT_WRITE,
		       VM_PROT_READ | VM_PROT_WRITE, VM_INHERIT_COPY));
  KERNEL_CALL (task_create (task, TRUE, &wired_task));
  wired_thread = test_thread_start (task, wire_page, 0);
  for (i = 0; i < 100; i++)
    {
      msleep (50);
      count = THREAD_BASIC_INFO_COUNT;
      KERNEL_CALL (thread_info (wired_thread, THREAD_BASIC_INFO,
				(thread_info_t) &info, &count));
      if (page_requests > 0 && info.run_state == TH_STATE_UNINTERRUPTIBLE)
	break;
    }
  if (page_requests == 0 || info.run_state != TH_STATE_UNINTERRUPTIBLE)
    {
      printf ("the thread does not wait for its page\n");
      failures++;
      goto out;
    }

  suspender = test_thread_start (task, suspend_wired, 0);
  for (i = 0; i < 200; i++)
    {
      msleep (50);
      count = THREAD_BASIC_INFO_COUNT;
      KERNEL_CALL (thread_info (suspender, THREAD_BASIC_INFO,
				(thread_info_t) &info, &count));
      if (info.run_state == TH_STATE_WAITING)
	{
	  if (++waits >= 2)
	    break;
	}
      else
	waits = 0;
    }
  if (waits < 2)
    {
      printf ("the suspender does not wait\n");
      failures++;
      goto out;
    }

  (void) thread_resume (wired_thread);
  for (i = 0; i < 100; i++)
    {
      msleep (50);
      if (suspender_done)
	break;
    }
  if (!suspender_done)
    {
      printf ("thread_suspend did not come back when the thread was resumed "
	      "while it waited for a page\n");
      failures++;
      goto out;
    }

  supply_page (page_control);
  for (i = 0; i < 100; i++)
    {
      msleep (50);
      if (wired_done)
	break;
    }
  if (!wired_done || wired_result != KERN_SUCCESS)
    {
      printf ("the wired thread did not finish after its page was given\n");
      failures++;
      goto out;
    }
  printf ("a suspension which a resume took away while the thread waited "
	  "for a page came back\n");

 out:
  return failures;
}

int
main (int argc, char *argv[], int envc, char *envp[])
{
  host_basic_info_data_t hbi;
  mach_msg_type_number_t hcount = HOST_BASIC_INFO_COUNT;
  int err;

  err = host_info (mach_host_self (), HOST_BASIC_INFO, (host_info_t) &hbi,
		   &hcount);
  ASSERT_RET (err, "host_info");
  failures += page_wait_stage ();
  if (hbi.avail_cpus < 2)
    {
      printf ("one processor only, the other stages are skipped\n");
      goto out;
    }

  /* The thread of this task which counts.  */
  count_thread = test_thread_start (mach_task_self (), counting_thread,
				    (void *) &count);
  use_other_processors (count_thread);

  /* Two callers of thread_suspend at the same moment.  */
  test_thread_start (mach_task_self (), suspend_thread_twice,
		     (void *) (uintptr_t) 0);
  test_thread_start (mach_task_self (), suspend_thread_twice,
		     (void *) (uintptr_t) 1);
  if (!wait_stage (&thread_done, 2, &at[0][0], 6,
		   "two callers of thread_suspend"))
    {
      failures++;
      goto out;
    }
  printf ("thread_suspend twice: %u and %u of %u calls returned while the "
	  "thread still ran\n", moved[0], moved[1], ROUNDS);
  failures += moved[0] + moved[1];

  /* The same with task_suspend, on a second task whose one thread counts.  */
  {
    vm_address_t page = 0;

    err = vm_allocate (mach_task_self (), &page, vm_page_size, TRUE);
    ASSERT_RET (err, "vm_allocate shared page");
    err = vm_inherit (mach_task_self (), page, vm_page_size,
		      VM_INHERIT_SHARE);
    ASSERT_RET (err, "vm_inherit");
    shared = (struct shared *) page;
    shared->count = 0;

    err = task_create (mach_task_self (), TRUE, &other_task);
    ASSERT_RET (err, "task_create");
    test_thread_start (other_task, counting_thread,
		       (void *) &shared->count);
  }
  test_thread_start (mach_task_self (), suspend_task_twice,
		     (void *) (uintptr_t) 0);
  test_thread_start (mach_task_self (), suspend_task_twice,
		     (void *) (uintptr_t) 1);
  if (!wait_stage (&task_done, 2, &task_at[0][0], 6,
		   "two callers of task_suspend"))
    {
      failures++;
      goto out;
    }
  printf ("task_suspend twice: %u and %u of %u calls returned while the "
	  "task's thread still ran\n", task_moved[0], task_moved[1],
	  TASK_ROUNDS);
  failures += task_moved[0] + task_moved[1];

  /* One suspends in a loop, another resumes in a loop: the suspend must
     always come back.  */
  test_thread_start (mach_task_self (), racer_suspend, 0);
  test_thread_start (mach_task_self (), racer_resume, 0);
  race_go = 1;
  {
    unsigned int last = 0;
    unsigned int quiet = 0;
    int i;

    for (i = 0; i < 1000; i++)	/* at most 10 seconds */
      {
	msleep (10);
	if (race_suspends >= RACE_SUSPENDS)
	  break;
	if (race_suspends != last)
	  {
	    last = race_suspends;
	    quiet = 0;
	  }
	else if (++quiet > 300)
	  {
	    printf ("thread_suspend did not come back while another thread "
		    "resumed the thread: %u suspends, %u resumes\n",
		    race_suspends, race_resumes);
	    failures++;
	    break;
	  }
      }
    if (race_suspends < RACE_SUSPENDS)
      {
	printf ("the suspend and resume race made %u suspends in 10 seconds\n",
		race_suspends);
	failures++;
      }
  }
  race_end = 1;
  printf ("suspend and resume race: %u suspends, %u resumes\n",
	  race_suspends, race_resumes);

 out:
  ASSERT (failures == 0, "a caller returned before its target was stopped, "
	  "or did not come back");
  return 0;
}
