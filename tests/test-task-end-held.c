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
 * A thread terminates its own task while another thread of that task stops
 * it, for a while or for a moment.  task_terminate holds the other thread
 * before that one can let go again, so the terminating thread must not stop:
 * nothing would ever resume it, the task would stay half terminated and its
 * port would never die.  The parent waits for the death of the task port.
 *
 * As that thread does not stop, it can wait for a processor when its processor
 * set is destroyed.  It must find one of the default set then.
 *
 * The other threads of the task must not find out while they still run: no call
 * that they make may fail because the task ends.
 */

#include <syscalls.h>
#include <testlib.h>

#include <mach/message.h>
#include <mach/notify.h>
#include <mach/mach_types.h>
#include <mach/memory_object.h>
#include <gnumach.user.h>
#include <mach.user.h>
#include <mach_port.user.h>
#include <mach_host.user.h>

#define ROUNDS		150	/* per variant, */
#define VARIANT_SECONDS	12	/* but no longer than this */
#define END_TIMEOUT	10000	/* milliseconds for a task to end */

enum variant { SUSPEND, ABORT, GET_STATE, VARIANTS };

static const char *const names[VARIANTS] = {
	"thread_suspend and thread_resume",
	"thread_abort",
	"thread_get_state",
};

/* Set by the parent before the child is created, which gets a copy.  */
static int variant, delay;

/* A page which a child shares with us.  */
static volatile struct {
	int ready;		/* its terminating thread runs */
	int end;		/* and may begin */
	int failed;		/* calls which said that the task ends */
} *shared;

/* Used by the two threads of the child.  */
static volatile thread_t victim;
static volatile int holding;

static void terminator(void *arg)
{
	victim = mach_thread_self();
	while (!holding)
		msleep(1);
	/* Call task_terminate at a different moment in each round.  */
	for (volatile int i = 0; i < delay; i++)
		;
	/* The call returns only where it was aborted before it began.  */
	for (;;)
		task_terminate(mach_task_self());
}

static void holder(void *arg)
{
	int err = KERN_SUCCESS;

	while (!victim)
		msleep(1);
	holding = 1;
	while (err == KERN_SUCCESS) {
		struct i386_thread_state state;
		mach_msg_type_number_t count = i386_THREAD_STATE_COUNT;

		switch (variant) {
		case SUSPEND:
			err = thread_suspend(victim);
			if (err == KERN_SUCCESS)
				err = thread_resume(victim);
			break;
		case ABORT:
			err = thread_abort(victim);
			break;
		case GET_STATE:
			err = thread_get_state(victim, i386_REGS_SEGS_STATE,
					       (thread_state_t) &state,
					       &count);
			break;
		}
	}
	shared->failed++;
	for (;;)
		msleep(1000);
}

static unsigned int seconds(void)
{
	time_value_t now;
	int err;

	err = host_get_time(mach_host_self(), &now);
	ASSERT_RET(err, "host_get_time");
	return now.seconds;
}

/* One child.  HOLDER_FIRST chooses which of its threads is created first, as
   the kernel may treat the two differently by their addresses.  */
static void one_round(mach_port_t notify, int round, int holder_first)
{
	mach_dead_name_notification_t msg;
	mach_port_t previous;
	thread_t threads[2];
	task_t child;
	int err;

	err = task_create(mach_task_self(), TRUE, &child);
	ASSERT_RET(err, "task_create");
	err = mach_port_request_notification(mach_task_self(), child,
					     MACH_NOTIFY_DEAD_NAME, 1, notify,
					     MACH_MSG_TYPE_MAKE_SEND_ONCE,
					     &previous);
	ASSERT_RET(err, "mach_port_request_notification");

	threads[0] = test_thread_start(child,
				       holder_first ? holder : terminator, 0);
	threads[1] = test_thread_start(child,
				       holder_first ? terminator : holder, 0);

	err = mach_msg(&msg.not_header, MACH_RCV_MSG | MACH_RCV_TIMEOUT,
		       0, sizeof msg, notify, END_TIMEOUT, MACH_PORT_NULL);
	if (err != MACH_MSG_SUCCESS) {
		printf("%s against task_terminate, round %d, %s first:"
		       " the task did not end\n", names[variant], round,
		       holder_first ? "holder" : "terminator");
		FAILURE("a task which terminates itself did not end");
	}
	ASSERT(msg.not_header.msgh_id == MACH_NOTIFY_DEAD_NAME
	       && msg.not_port == child, "unexpected notification");

	/* The name of the task and the one the notification added.  */
	err = mach_port_destroy(mach_task_self(), child);
	ASSERT_RET(err, "mach_port_destroy");
	for (int i = 0; i < 2; i++) {
		err = mach_port_deallocate(mach_task_self(), threads[i]);
		ASSERT_RET(err, "mach_port_deallocate");
	}
}

/* The first two parts.  The terminating thread has to wait for another thread
   of its task, which wires a page and cannot be interrupted until its pager has
   answered.

   Until then the port of the terminating thread has to stay.

   In the second part the only processor of the terminating thread's processor
   set gets something better to do meanwhile.  So the thread waits in the run
   queue of the set when the set loses its processor and is destroyed.  */

#define SET_ROUNDS		20
#define PAGES			(SET_ROUNDS + 1)
#define WORSE_PRIORITY		60

#define OBJECT_INIT		2200
#define OBJECT_DATA_REQUEST	2203

static mach_port_t object;
static volatile mach_port_t object_control;
static volatile int asked;	/* the page the pager was asked for, from 1 */
static vm_address_t region;	/* one page of the object for each round,
				   and one for the first part */

static volatile int spin;	/* the spinner's orders */
static volatile int spins;	/* what it does */

/* Return the data of the next item of a message and step past it.  */
static void *next_item(char **cursor)
{
	mach_msg_type_t *type = (mach_msg_type_t *) *cursor;
	char *data = *cursor + sizeof *type;
	vm_size_t bytes = (type->msgt_size * type->msgt_number + 7) / 8;

	*cursor = data + ((bytes + sizeof(uintptr_t) - 1)
			  & ~(sizeof(uintptr_t) - 1));
	return data;
}

static void pager(void *arg)
{
	union {
		mach_msg_header_t header;
		char space[256];
	} message;
	mach_port_t control;
	char *cursor;
	int err;

	for (;;) {
		err = mach_msg(&message.header, MACH_RCV_MSG, 0, sizeof message,
			       object, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
		ASSERT_RET(err, "mach_msg");
		cursor = message.space + sizeof message.header;
		control = *(mach_port_t *) next_item(&cursor);
		if (message.header.msgh_id == OBJECT_INIT) {
			err = memory_object_ready(control, FALSE,
						  MEMORY_OBJECT_COPY_NONE);
			ASSERT_RET(err, "memory_object_ready");
			object_control = control;
		} else if (message.header.msgh_id == OBJECT_DATA_REQUEST)
			asked = *(vm_offset_t *) next_item(&cursor)
				/ vm_page_size + 1;
	}
}

static void set_terminator(void *arg)
{
	/* The other thread keeps the address map locked, so have everything
	   in place that is needed from now on.  */
	task_terminate(MACH_PORT_NULL);
	shared->ready = 1;
	while (!shared->end)
		;
	for (;;)
		task_terminate(mach_task_self());
}

static void wirer(void *arg)
{
	int err = vm_wire(host_priv(), mach_task_self(),
			  region + (vm_address_t) arg * vm_page_size,
			  vm_page_size, VM_PROT_READ);

	ASSERT_RET(err, "vm_wire");
	/* It is held, but may come here before the next clock interrupt.  */
	for (;;)
		;
}

/* Wait until CHILD is being terminated.  */
static void wait_for_end(task_t child)
{
	thread_array_t threads;
	mach_msg_type_number_t n;
	int err, i, k;

	for (i = 0; ; i++) {
		err = task_threads(child, &threads, &n);
		if (err == KERN_FAILURE)
			break;
		ASSERT_RET(err, "task_threads");
		for (k = 0; k < n; k++)
			mach_port_deallocate(mach_task_self(), threads[k]);
		vm_deallocate(mach_task_self(), (vm_address_t) threads,
			      n * sizeof *threads);
		ASSERT(i < 1000, "task_terminate does not begin");
		msleep(10);
	}
	/* It waits for its other thread by now.  */
	msleep(20);
}

/* A child which can use the host's privileged port.  NOTIFY hears of its
   end.  */
static task_t new_child(mach_port_t notify)
{
	mach_port_t previous;
	task_t child;
	int err;

	err = task_create(mach_task_self(), TRUE, &child);
	ASSERT_RET(err, "task_create");
	err = mach_port_insert_right(child, host_priv(), host_priv(),
				     MACH_MSG_TYPE_COPY_SEND);
	ASSERT_RET(err, "mach_port_insert_right");
	err = mach_port_request_notification(mach_task_self(), child,
					     MACH_NOTIFY_DEAD_NAME, 1, notify,
					     MACH_MSG_TYPE_MAKE_SEND_ONCE,
					     &previous);
	ASSERT_RET(err, "mach_port_request_notification");
	return child;
}

static void test_others_stop_first(mach_port_t notify)
{
	mach_dead_name_notification_t msg;
	mach_port_type_t type;
	thread_t threads[2];
	task_t child;
	int err, i;

	shared->ready = shared->end = 0;
	asked = 0;
	child = new_child(notify);
	threads[0] = test_thread_start(child, set_terminator, 0);
	while (!shared->ready)
		msleep(1);
	threads[1] = test_thread_start(child, wirer, (void *) SET_ROUNDS);
	while (asked != SET_ROUNDS + 1)
		msleep(1);
	msleep(20);

	shared->end = 1;
	wait_for_end(child);
	err = mach_port_type(mach_task_self(), threads[0], &type);
	ASSERT_RET(err, "mach_port_type");
	err = memory_object_data_unavailable(object_control,
					     SET_ROUNDS * vm_page_size,
					     vm_page_size);
	ASSERT_RET(err, "memory_object_data_unavailable");
	err = mach_msg(&msg.not_header, MACH_RCV_MSG | MACH_RCV_TIMEOUT,
		       0, sizeof msg, notify, END_TIMEOUT, MACH_PORT_NULL);
	ASSERT_RET(err, "the task did not end");
	ASSERT(!(type & MACH_PORT_TYPE_DEAD_NAME),
	       "the terminating thread was dead while another one had not stopped");

	err = mach_port_destroy(mach_task_self(), child);
	ASSERT_RET(err, "mach_port_destroy");
	for (i = 0; i < 2; i++)
		mach_port_deallocate(mach_task_self(), threads[i]);
	printf("the other thread stopped first\n");
}

/* A thread of ours in the processor set of the terminating thread.  */
static void spinner(void *arg)
{
	while (!spin)
		msleep(1);
	spins = 1;
	while (spin)
		;
	spins = 0;
	thread_terminate(mach_thread_self());
	FAILURE("thread_terminate");
}

static void set_round(mach_port_t notify, int round, processor_t processor,
		      processor_set_t other)
{
	mach_dead_name_notification_t msg;
	processor_set_t set;
	processor_set_name_t name;
	thread_t threads[3];
	task_t child;
	int err, i;

	shared->ready = shared->end = 0;
	asked = 0;

	err = processor_set_create(host_priv(), &set, &name);
	ASSERT_RET(err, "processor_set_create");
	err = processor_assign(processor, set, TRUE);
	ASSERT_RET(err, "processor_assign");

	child = new_child(notify);
	threads[0] = test_thread_start(mach_task_self(), spinner, 0);
	err = thread_assign(threads[0], set);
	ASSERT_RET(err, "thread_assign");
	threads[1] = test_thread_start(child, set_terminator, 0);
	err = thread_priority(threads[1], WORSE_PRIORITY, FALSE);
	ASSERT_RET(err, "thread_priority");
	err = thread_assign(threads[1], set);
	ASSERT_RET(err, "thread_assign");
	while (!shared->ready)
		msleep(1);

	threads[2] = test_thread_start(child, wirer, (void *) (long) round);
	while (asked != round + 1)
		msleep(1);
	msleep(20);

	shared->end = 1;
	wait_for_end(child);

	spin = 1;
	while (!spins)
		msleep(1);
	err = memory_object_data_unavailable(object_control,
					     round * vm_page_size,
					     vm_page_size);
	ASSERT_RET(err, "memory_object_data_unavailable");
	msleep(20);
	err = processor_assign(processor, other, TRUE);
	ASSERT_RET(err, "processor_assign");
	spin = 0;
	err = processor_set_destroy(set);
	ASSERT_RET(err, "processor_set_destroy");

	err = mach_msg(&msg.not_header, MACH_RCV_MSG | MACH_RCV_TIMEOUT,
		       0, sizeof msg, notify, END_TIMEOUT, MACH_PORT_NULL);
	if (err != MACH_MSG_SUCCESS) {
		printf("round %d: the task did not end\n", round);
		FAILURE("a task did not end when its processor set went away");
	}

	while (spins)
		msleep(1);
	err = mach_port_destroy(mach_task_self(), child);
	ASSERT_RET(err, "mach_port_destroy");
	mach_port_deallocate(mach_task_self(), name);
	mach_port_deallocate(mach_task_self(), set);
	for (i = 0; i < 3; i++)
		mach_port_deallocate(mach_task_self(), threads[i]);
}

/* What the first two parts need.  */
static void prepare(void)
{
	vm_address_t page = 0;
	int err;

	err = vm_allocate(mach_task_self(), &page, vm_page_size, TRUE);
	ASSERT_RET(err, "vm_allocate");
	err = vm_inherit(mach_task_self(), page, vm_page_size,
			 VM_INHERIT_SHARE);
	ASSERT_RET(err, "vm_inherit");
	shared = (void *) page;

	err = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
				 &object);
	ASSERT_RET(err, "mach_port_allocate");
	err = mach_port_insert_right(mach_task_self(), object, object,
				     MACH_MSG_TYPE_MAKE_SEND);
	ASSERT_RET(err, "mach_port_insert_right");
	test_thread_start(mach_task_self(), pager, 0);
	err = vm_map(mach_task_self(), &region, PAGES * vm_page_size, 0,
		     TRUE, object, 0, FALSE, VM_PROT_READ | VM_PROT_WRITE,
		     VM_PROT_READ | VM_PROT_WRITE, VM_INHERIT_SHARE);
	ASSERT_RET(err, "vm_map");
}

static void test_set_goes_away(mach_port_t notify)
{
	processor_array_t processors;
	processor_set_t other;
	processor_set_name_t name;
	mach_msg_type_number_t n = 0;
	int err, round;

	err = host_processors(host_priv(), &processors, &n);
	ASSERT_RET(err, "host_processors");
	if (n < 2) {
		printf("one processor: no processor set can go away\n");
		return;
	}

	err = processor_set_create(host_priv(), &other, &name);
	ASSERT_RET(err, "processor_set_create");
	for (round = 0; round < SET_ROUNDS; round++)
		set_round(notify, round, processors[n - 1], other);
	err = processor_set_destroy(other);
	ASSERT_RET(err, "processor_set_destroy");
	printf("processor_set_destroy: %d tasks ended\n", round);
}

int main(int argc, char *argv[], int envc, char *envp[])
{
	mach_port_t notify;
	int err;

	err = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
				 &notify);
	ASSERT_RET(err, "mach_port_allocate");

	prepare();
	test_others_stop_first(notify);
	test_set_goes_away(notify);
	for (variant = 0; variant < VARIANTS; variant++) {
		unsigned int start = seconds();
		int round;

		for (round = 0; round < ROUNDS; round++) {
			if (seconds() - start >= VARIANT_SECONDS)
				break;
			delay = (round % 97) * 200;
			one_round(notify, round, round & 1);
		}
		printf("%s: %d tasks ended\n", names[variant], round);
		ASSERT(round > 0, "no round was run");
		if (shared->failed) {
			printf("in %d of them a call failed\n", shared->failed);
			FAILURE("a thread found out that its task ends");
		}
	}
	return 0;
}
