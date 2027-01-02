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

/* A task copies a page of an object with vm_copy or vm_write, and the page
   has to come from the task itself: one of its threads is the pager of the
   object.  The page comes only when this test says so.

   While the copy waits for that page, stopping the task from outside
   (task_suspend) or ending it (task_terminate) must return: the thread that
   copies must be waiting in a way that can be stopped.  Other tasks must not
   be held up by what it does until then: a task that shares the source page
   reads it while the copy waits for the destination.  And a copy of a page
   onto itself must return with the data as they were.

   Every wait here has a time limit, so that a kernel which does not return
   says so in a sentence instead of stopping the test.  The cases are all run
   and counted: the test fails at the end if any of them failed.  */

#include <syscalls.h>
#include <testlib.h>

#include <mach/machine/vm_param.h>
#include <mach/mach_types.h>
#include <mach/memory_object.h>
#include <mach/message.h>
#include <mach/task_info.h>

#include <gnumach.user.h>
#include <mach.user.h>
#include <mach_host.user.h>
#include <mach_port.user.h>

#define OBJECT_INIT		2200
#define OBJECT_DATA_REQUEST	2203

#define KERNEL_CALL(call) do {                  \
    kern_return_t kr_ = (call);                 \
    ASSERT_RET (kr_, #call);                    \
  } while (0)

/* The pages the pager supplies carry a value which tells them apart.  The
   second page of an object gets the next value.  */
#define PAGE_VALUE(off)		(0xA500UL + (off) / vm_page_size)
#define WRITE_VALUE		0xB2B2UL
#define SHARED_VALUE		0xC0DEUL

/* What the child task of a case does.  */
enum work
{
  WORK_COPY_SOURCE,	/* vm_copy, the source page is the one that is missing */
  WORK_COPY_DEST,	/* vm_copy, the destination page is missing */
  WORK_WRITE_DEST,	/* vm_write, the destination page is missing */
  WORK_COPY_SHARED,	/* vm_copy from a page of another task, destination missing */
  WORK_COPY_SELF,	/* vm_copy of a page of the object onto itself */
  WORK_COPY_CROSS,	/* two copies of two pages of one object, which cross */
};

/* How many times each of the two crossing copies is made.  */
#define CROSS_ITERATIONS	20000

/* The page which the test task and the child task share.  */
struct control
{
  volatile unsigned int work;
  volatile int strategy;	/* what the pager says in memory_object_ready */
  volatile int hold_offset;	/* the page the pager keeps back, or -1 */
  volatile unsigned long shared;	/* the page shared with the parent */

  volatile int init_done;	/* the pager has said memory_object_ready */
  volatile unsigned int requests;
  volatile unsigned long last_offset;
  volatile int held;		/* the pager keeps a page back */
  volatile unsigned long held_offset;
  volatile unsigned int supplied;

  volatile int told;		/* the parent: hand the held page over */
  volatile int quit;		/* the parent: the pager may end */

  volatile int copy_done;
  volatile int copy_result;
  volatile unsigned long copy_value;
  volatile unsigned long source_value;

  volatile int suspend_done;
  volatile int suspend_result;
  volatile int terminate_done;
  volatile int terminate_result;
  volatile int read_done;
  volatile unsigned long read_value;

  /* Two copies which cross: how far each thread came, and whether both
     have ended.  */
  volatile unsigned long cross_iter[2];
  volatile int cross_ended[2];
  volatile int cross_done;
  volatile int cross_failures;
  volatile int cross_result;
  volatile unsigned long cross_value[2];
};

static struct control *ctl;

/* Vars of the child task.  */
static mach_port_t object;
static vm_address_t src_address, dst_address, write_buffer;
static mach_port_t held_control;
static vm_offset_t held_offset;

/* Vars of the parent task.  */
static task_t stopped_task;
static int failures;

/* Return the data of the next item of a message, or the address of the data
   if it is not in the message, and step past it.  */
static void *
next_item (char **cursor)
{
  mach_msg_type_long_t *type = (mach_msg_type_long_t *) *cursor;
  boolean_t long_form = type->msgtl_header.msgt_longform;
  char *data = *cursor + (long_form ? sizeof *type : sizeof type->msgtl_header);
  vm_size_t bytes = long_form ? type->msgtl_size * type->msgtl_number
    : type->msgtl_header.msgt_size * type->msgtl_header.msgt_number;

  bytes = type->msgtl_header.msgt_inline ? (bytes + 7) / 8 : sizeof (void *);
  *cursor = data + ((bytes + sizeof (uintptr_t) - 1)
                    & ~(sizeof (uintptr_t) - 1));
  return data;
}

/* Give the kernel a page of the object with the value of OFFSET in it.  */
static void
supply_page (mach_port_t control, vm_offset_t offset)
{
  vm_address_t page = 0;

  KERNEL_CALL (vm_allocate (mach_task_self (), &page, vm_page_size, TRUE));
  *(volatile unsigned long *) page = PAGE_VALUE (offset);
  KERNEL_CALL (memory_object_data_supply (control, offset, page, vm_page_size,
                                          TRUE, VM_PROT_NONE, FALSE,
                                          MACH_PORT_NULL));
  ctl->supplied++;
}

/* Be the pager of the object.  Say it is ready; give the pages the copy asks
   for, but keep back the page at hold_offset until the parent says told.  */
static void
pager (void *arg)
{
  union
  {
    mach_msg_header_t header;
    char space[256];
  } message;

  for (;;)
    {
      mach_msg_return_t mr;
      mach_port_t control;
      vm_offset_t offset;
      char *cursor;

      if (ctl->quit)
        thread_terminate (mach_thread_self ());

      mr = mach_msg (&message.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
                     sizeof message, object, 20, MACH_PORT_NULL);
      if (mr == MACH_MSG_SUCCESS)
        {
          cursor = message.space + sizeof message.header;
          control = *(mach_port_t *) next_item (&cursor);
          if (message.header.msgh_id == OBJECT_INIT)
            {
              mach_port_t name = *(mach_port_t *) next_item (&cursor);

              KERNEL_CALL (memory_object_ready (control, FALSE,
                                          (memory_object_copy_strategy_t)
                                          ctl->strategy));
              KERNEL_CALL (mach_port_deallocate (mach_task_self (), control));
              KERNEL_CALL (mach_port_deallocate (mach_task_self (), name));
              ctl->init_done = 1;
            }
          else if (message.header.msgh_id == OBJECT_DATA_REQUEST)
            {
              offset = *(vm_offset_t *) next_item (&cursor);
              ctl->requests++;
              ctl->last_offset = offset;
              if (ctl->hold_offset >= 0
                  && offset == (vm_offset_t) ctl->hold_offset && !ctl->told)
                {
                  held_control = control;
                  held_offset = offset;
                  ctl->held_offset = offset;
                  ctl->held = 1;
                }
              else
                {
                  supply_page (control, offset);
                  KERNEL_CALL (mach_port_deallocate (mach_task_self (),
                                                     control));
                }
            }
          else
            {
              printf ("message %d for the pager\n", message.header.msgh_id);
              FAILURE ("an unexpected message for the pager");
            }
        }
      else if (mr == MACH_RCV_TIMED_OUT)
        {
          if (ctl->held && ctl->told && held_control != MACH_PORT_NULL)
            {
              supply_page (held_control, held_offset);
              KERNEL_CALL (mach_port_deallocate (mach_task_self (),
                                                 held_control));
              held_control = MACH_PORT_NULL;
              ctl->held = 0;
            }
        }
      else
        {
          printf ("mach_msg in the pager: %d\n", mr);
          FAILURE ("the pager cannot receive");
        }
    }
}

/* Do the copy, look at what came out, and end.  */
static void
copier (void *arg)
{
  unsigned int work = (unsigned int) (uintptr_t) arg;
  kern_return_t kr = KERN_SUCCESS;

  switch (work)
    {
    case WORK_COPY_SOURCE:
    case WORK_COPY_DEST:
      kr = vm_copy (mach_task_self (), src_address, vm_page_size,
                    dst_address);
      break;
    case WORK_WRITE_DEST:
      kr = vm_write (mach_task_self (), dst_address, (vm_offset_t) write_buffer,
                     vm_page_size);
      break;
    case WORK_COPY_SHARED:
      kr = vm_copy (mach_task_self (), (vm_offset_t) ctl->shared, vm_page_size,
                    dst_address);
      break;
    case WORK_COPY_SELF:
      kr = vm_copy (mach_task_self (), dst_address, vm_page_size,
                    dst_address);
      break;
    default:
      FAILURE ("no such work for the copier");
    }

  ctl->copy_result = kr;
  if (kr == KERN_SUCCESS)
    ctl->copy_value = *(volatile unsigned long *) dst_address;
  if ((work == WORK_COPY_SOURCE || work == WORK_COPY_DEST)
      && kr == KERN_SUCCESS)
    ctl->source_value = *(volatile unsigned long *) src_address;
  ctl->copy_done = 1;
  thread_terminate (mach_thread_self ());
}

/* One of the two copies which cross: copy one page of the object onto the
   other, many times, and say how far it came.  */
static void
cross_copier (void *arg)
{
  int me = (int) (uintptr_t) arg;
  vm_address_t from = me == 0 ? src_address : dst_address;
  vm_address_t to = me == 0 ? dst_address : src_address;
  unsigned long n;

  for (n = 0; n < CROSS_ITERATIONS; n++)
    {
      kern_return_t kr = vm_copy (mach_task_self (), from, vm_page_size, to);

      if (kr != KERN_SUCCESS)
        {
          ctl->cross_failures++;
          ctl->cross_result = kr;
          break;
        }
      ctl->cross_iter[me] = n + 1;
    }
  ctl->cross_ended[me] = 1;
  if (ctl->cross_ended[0] && ctl->cross_ended[1])
    {
      ctl->cross_value[0] = *(volatile unsigned long *) src_address;
      ctl->cross_value[1] = *(volatile unsigned long *) dst_address;
      ctl->cross_done = 1;
    }
  thread_terminate (mach_thread_self ());
}

/* Set the child task up: map the object, start the pager, then copy.  */
static void
child_setup (void *arg)
{
  unsigned int work = (unsigned int) (uintptr_t) arg;
  mach_port_t self = mach_task_self ();
  vm_address_t region = 0;
  unsigned int i;

  KERNEL_CALL (mach_port_allocate (self, MACH_PORT_RIGHT_RECEIVE, &object));
  KERNEL_CALL (mach_port_insert_right (self, object, object,
                                       MACH_MSG_TYPE_MAKE_SEND));

  if (work == WORK_COPY_SOURCE || work == WORK_COPY_DEST
      || work == WORK_WRITE_DEST || work == WORK_COPY_CROSS)
    {
      /* The object has two pages: the copy reads the first, writes the second. */
      KERNEL_CALL (vm_map (self, &region, 2 * vm_page_size, 0, TRUE, object,
                           0, FALSE, VM_PROT_READ | VM_PROT_WRITE,
                           VM_PROT_READ | VM_PROT_WRITE, VM_INHERIT_NONE));
      src_address = region;
      dst_address = region + vm_page_size;
    }
  else
    {
      KERNEL_CALL (vm_map (self, &region, vm_page_size, 0, TRUE, object,
                           0, FALSE, VM_PROT_READ | VM_PROT_WRITE,
                           VM_PROT_READ | VM_PROT_WRITE, VM_INHERIT_NONE));
      src_address = region;
      dst_address = region;
    }

  if (work == WORK_WRITE_DEST)
    {
      KERNEL_CALL (vm_allocate (self, &write_buffer, vm_page_size, TRUE));
      *(volatile unsigned long *) write_buffer = WRITE_VALUE;
    }
  if (work == WORK_COPY_SHARED)
    {
      /* Make the page of the other task hold something.  */
      *(volatile unsigned long *) ctl->shared = SHARED_VALUE;
    }

  test_thread_start (self, pager, (void *) (uintptr_t) work);

  for (i = 0; i < 1000 && !ctl->init_done; i++)
    msleep (10);
  ASSERT (ctl->init_done, "the pager has not said that it is ready");

  if (work == WORK_COPY_CROSS)
    {
      /* Bring both pages in before the two copies start, so that they find
         them in memory.  */
      unsigned long v0 = *(volatile unsigned long *) src_address;
      unsigned long v1 = *(volatile unsigned long *) dst_address;

      ASSERT (v0 == PAGE_VALUE (0) && v1 == PAGE_VALUE (vm_page_size),
              "the pages of the object do not hold their values");
      test_thread_start (self, cross_copier, (void *) (uintptr_t) 0);
      test_thread_start (self, cross_copier, (void *) (uintptr_t) 1);
    }
  else
    test_thread_start (self, copier, (void *) (uintptr_t) work);
  thread_terminate (mach_thread_self ());
}

/* Wait until *FLAG is not zero, at most MS milliseconds.  */
static int
wait_until (volatile int *flag, unsigned int ms)
{
  unsigned int waited = 0;

  while (!*flag && waited < ms)
    {
      msleep (50);
      waited += 50;
    }
  return *flag != 0;
}

/* Whether TASK is there.  When it has gone, its port is dead, or it is no
   longer that of a task.  */
static int
is_there (task_t task)
{
  struct task_basic_info info;
  mach_msg_type_number_t count = TASK_BASIC_INFO_COUNT;

  return ! task_info (task, TASK_BASIC_INFO, (task_info_t) &info, &count);
}

static void
suspend_in_thread (void *arg)
{
  ctl->suspend_result = task_suspend (stopped_task);
  ctl->suspend_done = 1;
  thread_terminate (mach_thread_self ());
}

static void
terminate_in_thread (void *arg)
{
  ctl->terminate_result = task_terminate (stopped_task);
  ctl->terminate_done = 1;
  thread_terminate (mach_thread_self ());
}

static void
read_shared (void *arg)
{
  ctl->read_value = *(volatile unsigned long *) ctl->shared;
  ctl->read_done = 1;
  thread_terminate (mach_thread_self ());
}

/* Make a shared page of this task, and a child task which shares it; make the
   page which the parent and the child both see hold the fields.  */
static void
new_shared_page (vm_address_t *page)
{
  KERNEL_CALL (vm_allocate (mach_task_self (), page, vm_page_size, TRUE));
  KERNEL_CALL (vm_inherit (mach_task_self (), *page, vm_page_size,
                           VM_INHERIT_SHARE));
}

/* Start a child task which does WORK.  SHARED is a page of this task, made
   with new_shared_page, or 0.  */
static task_t
start_child (unsigned int work, int strategy, int hold_offset,
             vm_address_t shared_page)
{
  vm_address_t page = 0;
  task_t child;
  unsigned int i;

  new_shared_page (&page);
  for (i = 0; i < vm_page_size / sizeof (unsigned long); i++)
    ((volatile unsigned long *) page)[i] = 0;
  ctl = (struct control *) page;
  ctl->work = work;
  ctl->strategy = strategy;
  ctl->hold_offset = hold_offset;
  ctl->shared = shared_page;

  KERNEL_CALL (task_create (mach_task_self (), TRUE, &child));
  test_thread_start (child, child_setup, (void *) (uintptr_t) work);
  return child;
}

/* Let the copier finish and compare what it copied with EXPECTED.  */
static int
finish_copy (const char *what, unsigned long expected)
{
  if (!wait_until (&ctl->copy_done, 5000))
    {
      printf ("%s: the copy did not finish after the page came\n", what);
      failures++;
      return 0;
    }
  if (ctl->copy_result != KERN_SUCCESS)
    {
      printf ("%s: the copy failed, %d\n", what, ctl->copy_result);
      failures++;
      return 0;
    }
  if (ctl->copy_value != expected)
    {
      printf ("%s: the copy holds %lx, not %lx\n", what, ctl->copy_value,
              expected);
      failures++;
      return 0;
    }
  ctl->quit = 1;
  return 1;
}

/* task_suspend from outside, then task_resume, then the page.  */
static int
suspend_case (unsigned int work, int hold_offset, const char *what)
{
  task_t child;

  child = start_child (work, MEMORY_OBJECT_COPY_DELAY, hold_offset, 0);
  if (!wait_until (&ctl->held, 10000))
    {
      printf ("%s: the pager was not asked for the page which was kept back\n",
              what);
      failures++;
      return 0;
    }

  stopped_task = child;
  test_thread_start (mach_task_self (), suspend_in_thread, 0);
  if (!wait_until (&ctl->suspend_done, 5000))
    {
      printf ("%s: task_suspend did not return in 5 seconds\n", what);
      failures++;
      return 0;
    }
  if (ctl->suspend_result != KERN_SUCCESS)
    {
      printf ("%s: task_suspend failed, %d\n", what, ctl->suspend_result);
      failures++;
      return 0;
    }
  if (ctl->copy_done)
    {
      printf ("%s: the copy finished while the task was suspended\n", what);
      failures++;
      return 0;
    }

  KERNEL_CALL (task_resume (child));
  ctl->told = 1;

  if (!finish_copy (what, work == WORK_WRITE_DEST ? WRITE_VALUE
                    : PAGE_VALUE (0)))
    return 0;
  return 1;
}

/* task_terminate from outside while the copy waits for its page.  */
static int
terminate_case (unsigned int work, int hold_offset, const char *what)
{
  task_t child;

  child = start_child (work, MEMORY_OBJECT_COPY_DELAY, hold_offset, 0);
  if (!wait_until (&ctl->held, 10000))
    {
      printf ("%s: the pager was not asked for the page which was kept back\n",
              what);
      failures++;
      return 0;
    }

  stopped_task = child;
  test_thread_start (mach_task_self (), terminate_in_thread, 0);
  if (!wait_until (&ctl->terminate_done, 5000))
    {
      printf ("%s: task_terminate did not return in 5 seconds\n", what);
      failures++;
      return 0;
    }
  if (ctl->terminate_result != KERN_SUCCESS)
    {
      printf ("%s: task_terminate failed, %d\n", what, ctl->terminate_result);
      failures++;
      return 0;
    }
  if (is_there (child))
    {
      msleep (100);
      if (is_there (child))
        {
          printf ("%s: the task is still there after task_terminate\n", what);
          failures++;
          return 0;
        }
    }
  return 1;
}

/* Another task reads the source page while the copy waits for its
   destination.  */
static int
shared_case (void)
{
  const char *what = "a task shares the source page";
  vm_address_t page = 0;

  new_shared_page (&page);
  (void) start_child (WORK_COPY_SHARED, MEMORY_OBJECT_COPY_DELAY, 0, page);
  if (!wait_until (&ctl->held, 10000))
    {
      printf ("%s: the pager was not asked for the destination page\n", what);
      failures++;
      return 0;
    }

  test_thread_start (mach_task_self (), read_shared, 0);
  if (!wait_until (&ctl->read_done, 1000))
    {
      printf ("%s: it could not read the source page in a second while the "
              "copy waits for the destination\n", what);
      failures++;
      return 0;
    }
  if (ctl->read_value != SHARED_VALUE)
    {
      printf ("%s: it read %lx, not %lx\n", what, ctl->read_value,
              SHARED_VALUE);
      failures++;
      return 0;
    }

  ctl->told = 1;
  return finish_copy (what, SHARED_VALUE);
}

/* vm_copy of a page of the object onto itself.  */
static int
self_case (int strategy, const char *what)
{
  (void) start_child (WORK_COPY_SELF, strategy, -1, 0);
  if (!wait_until (&ctl->copy_done, 5000))
    {
      printf ("%s: vm_copy of a page onto itself did not return in 5 seconds\n",
              what);
      failures++;
      return 0;
    }
  if (ctl->copy_result != KERN_SUCCESS)
    {
      printf ("%s: the copy failed, %d\n", what, ctl->copy_result);
      failures++;
      return 0;
    }
  if (ctl->copy_value != PAGE_VALUE (0))
    {
      printf ("%s: the page holds %lx, not %lx\n", what, ctl->copy_value,
              PAGE_VALUE (0));
      failures++;
      return 0;
    }
  ctl->quit = 1;
  return 1;
}

/* Two threads copy two pages of one object crosswise, many times.  On a
   kernel which holds the source's page while it waits for the destination's,
   they wait for each other for ever: the thread that is late says so.  */
static int
cross_case (void)
{
  const char *what = "two copies which cross";
  unsigned long before;

  (void) start_child (WORK_COPY_CROSS, MEMORY_OBJECT_COPY_NONE, -1, 0);
  /* However slow the machine is, they have to get on.  */
  do
    before = ctl->cross_iter[0] + ctl->cross_iter[1];
  while (!wait_until (&ctl->cross_done, 5000)
         && ctl->cross_iter[0] + ctl->cross_iter[1] != before);
  if (!ctl->cross_done)
    {
      printf ("%s: no copy in 5 seconds, after %lu and %lu\n", what,
              ctl->cross_iter[0], ctl->cross_iter[1]);
      failures++;
      return 0;
    }
  if (ctl->cross_failures != 0)
    {
      printf ("%s: the copies failed %d times, %d\n", what,
              ctl->cross_failures, ctl->cross_result);
      failures++;
      return 0;
    }
  if (ctl->cross_iter[0] != CROSS_ITERATIONS
      || ctl->cross_iter[1] != CROSS_ITERATIONS)
    {
      printf ("%s: the threads copied %lu and %lu times, not %d\n", what,
              ctl->cross_iter[0], ctl->cross_iter[1], CROSS_ITERATIONS);
      failures++;
      return 0;
    }
  if (!((ctl->cross_value[0] == PAGE_VALUE (0)
         && ctl->cross_value[1] == PAGE_VALUE (0))
        || (ctl->cross_value[0] == PAGE_VALUE (vm_page_size)
            && ctl->cross_value[1] == PAGE_VALUE (vm_page_size))))
    {
      printf ("%s: the pages hold %lx and %lx\n", what, ctl->cross_value[0],
              ctl->cross_value[1]);
      failures++;
      return 0;
    }
  ctl->quit = 1;
  return 1;
}

int
main (int argc, char *argv[], int envc, char *envp[])
{
  failures = 0;

  /* a. vm_copy; the source page is the one which does not come.  */
  if (suspend_case (WORK_COPY_SOURCE, 0, "source page, task_suspend"))
    printf ("source page, task_suspend: the task stopped and the copy went on\n");

  /* b. vm_copy; the destination page does not come.  */
  if (suspend_case (WORK_COPY_DEST, vm_page_size,
                    "destination page, vm_copy, task_suspend"))
    printf ("destination page, vm_copy, task_suspend: the task stopped and "
            "the copy went on\n");

  /* b. the same with vm_write.  */
  if (suspend_case (WORK_WRITE_DEST, vm_page_size,
                    "destination page, vm_write, task_suspend"))
    printf ("destination page, vm_write, task_suspend: the task stopped and "
            "the copy went on\n");

  /* c. task_terminate instead, in both cases.  */
  if (terminate_case (WORK_COPY_SOURCE, 0,
                      "source page, task_terminate"))
    printf ("source page, task_terminate: the task was ended\n");
  if (terminate_case (WORK_COPY_DEST, vm_page_size,
                      "destination page, vm_copy, task_terminate"))
    printf ("destination page, vm_copy, task_terminate: the task was ended\n");
  if (terminate_case (WORK_WRITE_DEST, vm_page_size,
                      "destination page, vm_write, task_terminate"))
    printf ("destination page, vm_write, task_terminate: the task was ended\n");

  /* d. another task reads the source page while the copy waits for the
     destination.  */
  if (shared_case ())
    printf ("shared source page: the other task read it while the copy waited\n");

  /* e. a page of an object onto itself; the pager supplies it.  */
  if (self_case (MEMORY_OBJECT_COPY_NONE,
                 "page onto itself, copy strategy NONE"))
    printf ("page onto itself, copy strategy NONE: unchanged\n");
  if (self_case (MEMORY_OBJECT_COPY_DELAY,
                 "page onto itself, copy strategy DELAY"))
    printf ("page onto itself, copy strategy DELAY: unchanged\n");

  /* f. two threads copy two pages of one object crosswise.  */
  if (cross_case ())
    printf ("two copies which cross: both threads ended\n");

  ASSERT (failures == 0, "a case did not pass");
  return 0;
}
