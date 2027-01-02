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
 * The word of a gsync call can be in a page which is not in memory.  While the
 * call waits for the page, it must not keep others from using the same hash
 * bucket or from changing the map, and it has to go away when its thread is
 * aborted or terminated, even if the page never comes.
 *
 * The test is the pager of the pages, so it decides when they come.  A kernel
 * which gets this wrong locks up threads for good.  So each case has a task
 * and addresses of its own, other threads make the calls which could hang, and
 * each result is printed at once.
 */

#include <syscalls.h>
#include <testlib.h>

#include <mach/machine/vm_param.h>
#include <mach/mach_types.h>
#include <mach/memory_object.h>
#include <mach/message.h>
#include <mach/thread_switch.h>
#include <mach/vm_prot.h>

#include <gnumach.user.h>
#include <mach.user.h>
#include <mach_host.user.h>
#include <mach_port.user.h>

#ifndef GSYNC_QUAD
# define GSYNC_QUAD	0x02
# define GSYNC_TIMED	0x04
# define GSYNC_MUTATE	0x10
#endif

#define RW		(VM_PROT_READ | VM_PROT_WRITE)
#define VALUE		0x600dU
/* How long something may take which should not have to wait.  */
#define PATIENCE_MS	2000
#define STEP_MS		20

#define PAGER_INIT		2200
#define PAGER_DATA_REQUEST	2203

/* What a thread has to do, and what came of it.  These are in memory which
   the child tasks share.  */
struct call
{
  void (*run)(struct call *);
  volatile int hold;		/* not yet */
  task_t task;			/* null: the task of the thread */
  thread_t thread;
  vm_address_t addr;
  unsigned int value;
  int flags;
  struct call *until;
  volatile int count, flushes;
  volatile kern_return_t result;
  volatile int done;
};

#define CALLS		128
static struct call *calls;
static int calls_used;
static volatile int *stop;

static int failures;

static void begin(const char *name)
{
  printf("gsync fault, %s:\n", name);
}

static void check(const char *name, const char *what, bool right)
{
  printf("gsync fault, %s, %s: %s\n", name, what, right ? "right" : "WRONG");
  if (!right)
    failures++;
}

/*
 * Threads
 */

static void caller(void *arg)
{
  struct call *c = arg;

  while (c->hold)
    msleep(1);
  c->run(c);
  __sync_synchronize();
  c->done = 1;
  thread_terminate(mach_thread_self());
  FAILURE("thread_terminate");
}

static struct call *new_call(void (*run)(struct call *), task_t task,
                             vm_address_t addr)
{
  ASSERT(calls_used < CALLS, "too many calls");
  struct call *c = &calls[calls_used++];
  c->run = run;
  c->task = task;
  c->addr = addr;
  return c;
}

/* Let a thread of TASK do it.  */
static struct call *start(task_t task, struct call *c)
{
  c->thread = test_thread_start(task, caller, c);
  return c;
}

static bool returned(struct call *c)
{
  for (int ms = 0; ms < PATIENCE_MS && !c->done; ms += STEP_MS)
    msleep(STEP_MS);
  return c->done;
}

static task_t task_of(struct call *c)
{
  return c->task != MACH_PORT_NULL ? c->task : mach_task_self();
}

static void do_wait(struct call *c)
{
  c->result = gsync_wait(task_of(c), c->addr, 0, 0, 0, c->flags);
}

static void do_wake(struct call *c)
{
  c->result = gsync_wake(task_of(c), c->addr, c->value, c->flags);
}

/* Wake until the other call has returned.  */
static void do_wake_until(struct call *c)
{
  for (int i = 0; i < 200 && !c->until->done; i++) {
    gsync_wake(task_of(c), c->addr, 0, 0);
    msleep(STEP_MS);
  }
}

static void do_allocate(struct call *c)
{
  vm_address_t addr = 0;
  c->result = vm_allocate(task_of(c), &addr, vm_page_size, TRUE);
}

static void do_abort(struct call *c)
{
  c->result = thread_abort(c->thread);
}

static void do_terminate_thread(struct call *c)
{
  c->result = thread_terminate(c->thread);
}

static void do_terminate_task(struct call *c)
{
  c->result = task_terminate(c->task);
}

/* Abort or terminate the thread which makes the call VICTIM.  */
static bool stop_thread(void (*run)(struct call *), struct call *victim)
{
  struct call *c = new_call(run, MACH_PORT_NULL, 0);

  c->thread = victim->thread;
  test_thread_start(mach_task_self(), caller, c);
  return returned(c) && c->result == KERN_SUCCESS;
}

/* Where there is another processor, move THREAD to it.  All but the first one
   are in a processor set of their own, which also exists without them.  */
static bool use_other_processors(thread_t thread)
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
    return false;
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
    return true;
  }
  return false;
}

/* Start a thread like start(), on another processor if there is one.  */
static bool start_elsewhere(task_t task, struct call *c)
{
  bool other;

  c->hold = 1;
  start(task, c);
  other = use_other_processors(c->thread);
  c->hold = 0;
  return other;
}

/*
 * The pager
 */

struct object
{
  mach_port_t port;
  mach_port_t control;
  vm_offset_t offset;
  vm_size_t length;
  int requests;
};

/* Return the data of the next item of a message and step past it.  */
static void *next_item(char **cursor)
{
  mach_msg_type_t *type = (mach_msg_type_t *)*cursor;
  char *data = *cursor + sizeof *type;
  vm_size_t bytes = (type->msgt_size * type->msgt_number + 7) / 8;

  *cursor = data + ((bytes + sizeof(uintptr_t) - 1)
                    & ~(sizeof(uintptr_t) - 1));
  return data;
}

/* Receive a message for the object.  Take note of a request for a page, but
   do not answer it.  */
static bool serve(struct object *o, mach_msg_timeout_t timeout)
{
  union
  {
    mach_msg_header_t header;
    char space[512];
  } message;
  char *cursor = message.space + sizeof message.header;
  int err;

  err = mach_msg(&message.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
                 sizeof message, o->port, timeout, MACH_PORT_NULL);
  if (err == MACH_RCV_TIMED_OUT)
    return false;
  ASSERT_RET(err, "receive for the pager");

  switch (message.header.msgh_id) {
  case PAGER_INIT:
    o->control = *(mach_port_t *)next_item(&cursor);
    err = memory_object_ready(o->control, FALSE, MEMORY_OBJECT_COPY_NONE);
    ASSERT_RET(err, "memory_object_ready");
    break;
  case PAGER_DATA_REQUEST:
    o->control = *(mach_port_t *)next_item(&cursor);
    o->offset = *(vm_offset_t *)next_item(&cursor);
    o->length = *(vm_size_t *)next_item(&cursor);
    o->requests++;
    break;
  }
  return true;
}

/* Wait until the kernel has asked for COUNT pages in all.  */
static bool asked(struct object *o, int count)
{
  for (int ms = 0; ms < 2 * PATIENCE_MS && o->requests < count; )
    if (!serve(o, STEP_MS))
      ms += STEP_MS;
  return o->requests >= count;
}

/* The page asked for last is empty.  */
static void answer(struct object *o)
{
  int err = memory_object_data_unavailable(o->control, o->offset, o->length);
  ASSERT_RET(err, "memory_object_data_unavailable");
}

/*
 * Cases
 */

/* A task with PAGES pages of an object at an address which is not in the same
   hash bucket as those of the other cases, where the hash allows for that.  */
static vm_address_t new_task(int number, int pages, task_t *task,
                             struct object *o)
{
  vm_address_t addr = 0x20000000UL + number * 0x8000000UL;
  int err;

  memset(o, 0, sizeof *o);
  err = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
                           &o->port);
  ASSERT_RET(err, "mach_port_allocate");
  err = mach_port_insert_right(mach_task_self(), o->port, o->port,
                               MACH_MSG_TYPE_MAKE_SEND);
  ASSERT_RET(err, "mach_port_insert_right");
  err = task_create(mach_task_self(), TRUE, task);
  ASSERT_RET(err, "task_create");
  err = vm_map(*task, &addr, pages * vm_page_size, 0, FALSE, o->port, 0,
               FALSE, RW, RW, VM_INHERIT_NONE);
  ASSERT_RET(err, "vm_map");
  return addr + number * 32;
}

static unsigned int word_in(task_t task, vm_address_t addr)
{
  vm_address_t page = addr & ~(vm_page_size - 1);
  vm_offset_t data;
  mach_msg_type_number_t count;
  int err = vm_read(task, page, vm_page_size, &data, &count);

  ASSERT_RET(err, "vm_read");
  return *(unsigned int *)(data + (addr - page));
}

/* A wait or a wake, by the task whose memory it is or by another one, for
   which a page has to come.  */
static void test_missing_page(const char *name, int number, bool wake,
                              bool own)
{
  struct object o;
  task_t task;
  vm_address_t addr = new_task(number, 1, &task, &o);
  struct call *c;

  begin(name);
  c = new_call(wake ? do_wake : do_wait, own ? MACH_PORT_NULL : task, addr);
  if (wake) {
    c->flags = GSYNC_MUTATE;
    c->value = VALUE;
  }
  start(own ? task : mach_task_self(), c);
  if (!asked(&o, 1)) {
    check(name, "asks for the page", false);
    return;
  }

  check(name, "others use the bucket",
        returned(start(mach_task_self(), new_call(do_wake, task, addr))));
  check(name, "others change the map",
        returned(start(mach_task_self(), new_call(do_allocate, task, 0))));

  answer(&o);
  if (!wake) {
    struct call *waker = new_call(do_wake_until, task, addr);
    waker->until = c;
    start(mach_task_self(), waker);
  }
  bool right = returned(c) && c->result == KERN_SUCCESS;
  check(name, "goes on with the page", right);
  if (wake && right)
    check(name, "stores the value", word_in(task, addr) == VALUE);
}

/* Both pages of a pair of words have to come.  */
static void test_two_pages(int number)
{
  const char *name = "wait for two words in two pages";
  struct object o;
  task_t task;
  vm_address_t addr = new_task(number, 2, &task, &o);
  struct call *c, *waker;

  begin(name);
  addr = (addr & ~(vm_page_size - 1)) + vm_page_size - sizeof(int);
  c = new_call(do_wait, MACH_PORT_NULL, addr);
  c->flags = GSYNC_QUAD;
  start(task, c);
  bool first = asked(&o, 1) && o.offset == 0;
  if (first)
    answer(&o);
  bool second = first && asked(&o, 2) && o.offset == vm_page_size;
  if (second)
    answer(&o);
  check(name, "asks for both pages", second);

  waker = new_call(do_wake_until, task, addr);
  waker->until = c;
  start(mach_task_self(), waker);
  check(name, "goes on with the pages",
        returned(c) && c->result == KERN_SUCCESS);
}

/* The page is taken away again and again.  On another processor that can also
   happen between the page's arrival and the next look at the word.  */
#define FLUSHES		200

static void do_flushed_calls(struct call *c)
{
  while (!*stop) {
    int flushes = c->flushes;

    /* The word is always zero.  */
    c->result = gsync_wait(task_of(c), c->addr, 1, 0, 0, 0);
    if (c->result != KERN_INVALID_ARGUMENT)
      return;
    gsync_wake(task_of(c), c->addr, 0, GSYNC_MUTATE);
    c->count++;
    while (c->flushes == flushes && !*stop)
      thread_switch(MACH_PORT_NULL, SWITCH_OPTION_DEPRESS, 10);
  }
}

static void test_flushed_page(const char *name, int number, bool own)
{
  struct object o;
  task_t task;
  vm_address_t addr = new_task(number, 1, &task, &o);
  struct call *c = new_call(do_flushed_calls, own ? MACH_PORT_NULL : task,
                            addr);
  int answered = 0, err;
  bool other;

  begin(name);
  *stop = 0;
  other = start_elsewhere(own ? task : mach_task_self(), c);
  for (int ms = 0; !c->done && ms < 5 * PATIENCE_MS; ) {
    if (!serve(&o, 1))
      ms += 10;
    if (o.requests > answered) {
      answered = o.requests;
      answer(&o);
      if (!other)
        continue;
      for (volatile int i = 0; i < c->flushes % 50 * 400; i++)
        ;
    }
    if (!answered)
      continue;
    if (c->flushes == FLUSHES) {
      *stop = 1;
      continue;
    }
    err = memory_object_lock_request(o.control, 0, vm_page_size,
                                     MEMORY_OBJECT_RETURN_NONE, TRUE,
                                     VM_PROT_NO_CHANGE, MACH_PORT_NULL);
    ASSERT_RET(err, "memory_object_lock_request");
    c->flushes++;
  }
  *stop = 1;
  printf("flushed %d times from %s processor, asked for %d times, %d calls\n",
         c->flushes, other ? "another" : "the same", o.requests, c->count);
  check(name, "the calls get done",
        c->done && c->result == KERN_INVALID_ARGUMENT);
  check(name, "the page was missing", o.requests > FLUSHES / 4);
}

/* Pages which are used for the first time, while another thread changes the map
   all the time, on another processor if there is one.  How many calls get done
   in this time does not matter, the two also slow each other down.  But when
   they lock each other up, they do not come back.  */
#define FRESH_PAGES	2048
#define FRESH_MS	500

static void do_fresh_pages(struct call *c)
{
  do {
    vm_offset_t addr = 0;
    c->result = syscall_vm_allocate(mach_task_self(), &addr,
                                    FRESH_PAGES * vm_page_size, TRUE);
    if (c->result != KERN_SUCCESS)
      return;
    for (int page = 0; page < FRESH_PAGES && (page == 0 || !*stop); page++) {
      c->result = gsync_wait(mach_task_self(), addr + page * vm_page_size,
                             1, 0, 0, 0);
      if (c->result != KERN_INVALID_ARGUMENT)
        return;
      c->count++;
    }
    syscall_vm_deallocate(mach_task_self(), addr, FRESH_PAGES * vm_page_size);
  } while (!*stop);
}

static void do_change_map(struct call *c)
{
  while (!*stop) {
    vm_offset_t addr = 0;
    c->result = syscall_vm_allocate(mach_task_self(), &addr, vm_page_size,
                                    TRUE);
    if (c->result != KERN_SUCCESS)
      return;
    syscall_vm_deallocate(mach_task_self(), addr, vm_page_size);
  }
}

static void test_fresh_pages(void)
{
  const char *name = "fresh pages while the map changes";
  struct call *fresh, *change;
  task_t task;
  int err = task_create(mach_task_self(), TRUE, &task);

  ASSERT_RET(err, "task_create");
  begin(name);
  *stop = 0;
  change = new_call(do_change_map, MACH_PORT_NULL, 0);
  printf("the map is changed on %s processor\n",
         start_elsewhere(task, change) ? "another" : "the same");
  fresh = start(task, new_call(do_fresh_pages, MACH_PORT_NULL, 0));
  for (int ms = 0; ms < (fresh->count ? FRESH_MS : PATIENCE_MS) && !fresh->done;
       ms += STEP_MS)
    msleep(STEP_MS);
  *stop = 1;
  check(name, "the calls get done",
        returned(fresh) && fresh->result == KERN_INVALID_ARGUMENT);
  check(name, "the map can be changed",
        returned(change) && change->result == KERN_SUCCESS);
  printf("%d calls\n", fresh->count);
}

/* The page never comes.  */
static void test_abort(const char *name, int number, bool own)
{
  struct object o;
  task_t task;
  vm_address_t addr = new_task(number, 1, &task, &o);
  struct call *c;

  begin(name);
  c = start(own ? task : mach_task_self(),
            new_call(do_wait, own ? MACH_PORT_NULL : task, addr));
  if (!asked(&o, 1)) {
    check(name, "asks for the page", false);
    return;
  }
  check(name, "thread_abort returns", stop_thread(do_abort, c));
  bool right = returned(c) && (c->result == KERN_INTERRUPTED
                               || c->result == MACH_RCV_INTERRUPTED);
  if (c->done && !right)
    printf("the wait returned 0x%x\n", c->result);
  check(name, "is interrupted", right);
}

static void test_terminate(int number)
{
  const char *name = "page which never comes";
  struct object o;
  task_t task;
  vm_address_t addr = new_task(number, 4, &task, &o);
  struct call *c[4];

  begin(name);
  for (int i = 0; i < 4; i++) {
    bool wake = i & 1, own = i & 2;
    c[i] = new_call(wake ? do_wake : do_wait, own ? MACH_PORT_NULL : task,
                    addr + i * vm_page_size);
    c[i]->flags = wake ? GSYNC_MUTATE : 0;
    start(own ? task : mach_task_self(), c[i]);
  }
  if (!asked(&o, 4)) {
    check(name, "all calls ask for their pages", false);
    return;
  }
  check(name, "a waiting thread can be terminated",
        stop_thread(do_terminate_thread, c[0]));
  check(name, "a waking thread can be terminated",
        stop_thread(do_terminate_thread, c[1]));
  check(name, "the task can be terminated",
        returned(start(mach_task_self(),
                       new_call(do_terminate_task, task, 0))));
}

/* The pager cannot get the page.  */
static void test_error(const char *name, int number, bool own)
{
  struct object o;
  task_t task;
  vm_address_t addr = new_task(number, 1, &task, &o);
  struct call *c;
  int err;

  begin(name);
  c = start(own ? task : mach_task_self(),
            new_call(do_wait, own ? MACH_PORT_NULL : task, addr));
  if (!asked(&o, 1)) {
    check(name, "asks for the page", false);
    return;
  }
  err = memory_object_data_error(o.control, o.offset, o.length,
                                 KERN_MEMORY_ERROR);
  ASSERT_RET(err, "memory_object_data_error");
  check(name, "fails", returned(c) && c->result == KERN_INVALID_ADDRESS);
}

/* A pair of words in two pages of another task.  The kernel looks at one page
   of another task only, so it must not take the second word from whatever comes
   next in its own memory.  */
static void test_pair_in_another_task(void)
{
  const char *name = "wait in another task for two words in two pages";
  vm_address_t addr = 0;
  task_t task;
  int err = task_create(mach_task_self(), TRUE, &task);

  ASSERT_RET(err, "task_create");
  begin(name);
  err = vm_allocate(task, &addr, 2 * vm_page_size, TRUE);
  ASSERT_RET(err, "vm_allocate");
  err = gsync_wait(task, addr + vm_page_size - sizeof(int), 0, 0, 100,
                   GSYNC_QUAD | GSYNC_TIMED);
  if (err != KERN_INVALID_ADDRESS)
    printf("the wait returned 0x%x\n", err);
  check(name, "is refused", err == KERN_INVALID_ADDRESS);
}

static void prepare(void)
{
  vm_address_t shared = 0;
  vm_size_t size = (sizeof(struct call) * CALLS + 2 * vm_page_size - 1)
                   & ~(vm_page_size - 1);
  int err;

  err = vm_allocate(mach_task_self(), &shared, size, TRUE);
  ASSERT_RET(err, "vm_allocate");
  err = vm_inherit(mach_task_self(), shared, size, VM_INHERIT_SHARE);
  ASSERT_RET(err, "vm_inherit");
  stop = (volatile int *)shared;
  calls = (struct call *)(shared + 64);
}

static void finish(void)
{
  printf("gsync fault: %d wrong\n", failures);
  ASSERT(failures == 0, "a call got in the way of others");
}

int main(int argc, char *argv[], int envc, char *envp[])
{
  prepare();

  test_missing_page("wait", 0, false, true);
  test_missing_page("wake with a value", 1, true, true);
  test_missing_page("wait in another task", 2, false, false);
  test_missing_page("wake with a value in another task", 3, true, false);
  test_two_pages(4);
  test_flushed_page("page which is taken away again", 5, true);
  test_flushed_page("page of another task which is taken away again", 6,
                    false);
  test_fresh_pages();

  /* A kernel which cannot do these keeps its processor busy from here on. */
  test_abort("wait for a page which never comes", 7, true);
  test_abort("wait in another task for a page which never comes", 8, false);
  test_terminate(9);

  /* And here it may crash. */
  test_error("wait for a page with an error", 10, true);
  test_error("wait in another task for a page with an error", 11, false);
  test_pair_in_another_task();

  finish();
  return 0;
}
