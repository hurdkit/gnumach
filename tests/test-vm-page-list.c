/* The data of a message to a memory object is taken from the sender page by
   page, 64 at a time.

   The first 64 pages can end where an entry of the map ends.  This must not
   change the map.  And when a page behind them cannot be provided, the thread
   has to come back.

   When a page is not there the kernel unlocks the map and waits for it.  First
   this is a wait for a pager, while the kernel already has another page of the
   message.  A thread which removes or wires the memory meanwhile must not wait
   for that page with the map locked, since the other one needs the map to go
   on.  The page which is not there can also be the other page itself.  Then it
   is a wait for free memory, while the memory of the message is removed.  Other
   objects take the place of its object, with pages of their own.  The message
   must not get one of these.

   Between these, one thread sends memory which was copied, but not yet written
   to, while another reads it.  Both lock the object of the copy and the one of
   the original, and must do so in the same order.  */

#include <syscalls.h>
#include <testlib.h>

#include <mach/machine/vm_param.h>
#include <mach/mach_types.h>
#include <mach/memory_object.h>
#include <mach/message.h>
#include <mach/thread_info.h>

#include <gnumach.user.h>
#include <mach.user.h>
#include <mach_host.user.h>
#include <mach_port.user.h>

#define OBJECT_INIT		2200
#define OBJECT_DATA_REQUEST	2203
#define OBJECT_DATA_RETURN	2208

/* Of these regions each has an object of its own.  */
#define OTHERS		64
#define MARK		0x6f746872

/* As many pages as the kernel takes at a time.  */
#define LIST		64
/* How long to send copied memory, in ms.  */
#define SENDING		5000

/* In steps of 50 ms: how long a thread has to stand still to count as waiting,
   and how long it may take to come back.  The first is short, because a kernel
   may terminate the largest task when memory stays used up.  */
#define STILL		5
#define PATIENCE	200
/* How many threads try to send when there is no free memory.  */
#define TRIES		8

#define KERNEL_CALL(call) do {                  \
    kern_return_t kr_ = (call);                 \
    ASSERT_RET (kr_, #call);                    \
  } while (0)

/* A memory object of one page or more which this program manages.  */
struct object
{
  mach_port_t port;
  volatile mach_port_t control;
  volatile int requests;
  volatile int returned;	/* a page came back, which began with */
  volatile int value;
};

/* A message with data for an object.  */
struct supply
{
  volatile int hold;		/* not yet */
  struct object *to;
  vm_address_t data;
  vm_size_t size;
  boolean_t precious;
  volatile kern_return_t result;
  volatile int done;
};

static mach_port_t task;
static volatile unsigned int touched;
static volatile int privileged;
static volatile int enough;
static volatile int finished;

/* Return the data of the next item of a message and step past it.  Of pages
   which come with the message, this is only their address.  */
static void *
next_item (char **cursor)
{
  mach_msg_type_long_t *type = (mach_msg_type_long_t *) *cursor;
  char *data = *cursor + sizeof type->msgtl_header;
  vm_size_t bytes = (type->msgtl_header.msgt_size
                     * type->msgtl_header.msgt_number + 7) / 8;

  if (type->msgtl_header.msgt_longform)
    data = *cursor + sizeof *type;
  if (!type->msgtl_header.msgt_inline)
    bytes = sizeof (vm_address_t);
  *cursor = data + ((bytes + sizeof (uintptr_t) - 1)
                    & ~(sizeof (uintptr_t) - 1));
  return data;
}

/* Count the requests for data, and answer none.  Look at each page which comes
   back, and free it: when memory is short, a kernel can wait for that.  */
static void
pager (void *arg)
{
  struct object *object = arg;
  union
  {
    mach_msg_header_t header;
    char space[256];
  } message;
  mach_port_t control;
  vm_address_t data;
  char *cursor;

  while (1)
    {
      KERNEL_CALL (mach_msg (&message.header, MACH_RCV_MSG, 0, sizeof message,
                             object->port, MACH_MSG_TIMEOUT_NONE,
                             MACH_PORT_NULL));
      cursor = message.space + sizeof message.header;
      control = *(mach_port_t *) next_item (&cursor);
      if (message.header.msgh_id == OBJECT_INIT)
        {
          KERNEL_CALL (memory_object_ready (control, FALSE,
                                            MEMORY_OBJECT_COPY_DELAY));
          object->control = control;
        }
      else if (message.header.msgh_id == OBJECT_DATA_REQUEST)
        object->requests++;
      else if (message.header.msgh_id == OBJECT_DATA_RETURN)
        {
          next_item (&cursor);	/* the offset */
          data = *(vm_address_t *) next_item (&cursor);
          object->value = *(int *) data;
          KERNEL_CALL (syscall_vm_deallocate (task, data, vm_page_size));
          object->returned = 1;
        }
    }
}

/* Map PAGES pages of OBJECT at ADDRESS, or anywhere if that is 0.  */
static vm_address_t
map_object (struct object *object, vm_address_t address, int pages)
{
  KERNEL_CALL (vm_map (task, &address, pages * vm_page_size, 0, address == 0,
                       object->port, 0, FALSE, VM_PROT_READ, VM_PROT_READ,
                       VM_INHERIT_NONE));
  return address;
}

/* Make a new object of PAGES pages and map it.  */
static vm_address_t
new_object (struct object *object, int pages)
{
  vm_address_t address;
  int i;

  KERNEL_CALL (mach_port_allocate (task, MACH_PORT_RIGHT_RECEIVE,
                                   &object->port));
  KERNEL_CALL (mach_port_insert_right (task, object->port, object->port,
                                       MACH_MSG_TYPE_MAKE_SEND));
  test_thread_start (task, pager, object);
  address = map_object (object, 0, pages);
  for (i = 0; i < PATIENCE && !object->control; i++)
    msleep (50);
  ASSERT (object->control, "the kernel did not take the object");
  return address;
}

/* Get a region of two pages with an object of its own: others can neither be
   added to it nor get a place beside it.  */
static vm_address_t
new_region (void)
{
  vm_address_t address = 0;

  KERNEL_CALL (syscall_vm_allocate (task, &address, 4 * vm_page_size, TRUE));
  KERNEL_CALL (syscall_vm_deallocate (task, address, vm_page_size));
  KERNEL_CALL (syscall_vm_deallocate (task, address + 3 * vm_page_size,
                                      vm_page_size));
  return address + vm_page_size;
}

static void
supply (void *arg)
{
  struct supply *s = arg;

  while (s->hold)
    msleep (50);
  s->result = memory_object_data_supply (s->to->control, 0, s->data, s->size,
                                         FALSE, VM_PROT_NONE, s->precious,
                                         MACH_PORT_NULL);
  s->done = 1;
  thread_terminate (mach_thread_self ());
  FAILURE ("thread_terminate");
}

/* Use up the free memory, page by page, until some is given back.  */
static void
use_up (void *arg)
{
  vm_address_t address = *(vm_address_t *) arg;

  while (!privileged)
    msleep (50);
  while (!enough)
    {
      *(volatile int *) (address + touched * vm_page_size) = 1;
      touched++;
    }
  thread_terminate (mach_thread_self ());
  FAILURE ("thread_terminate");
}

static void
remove_page (void *arg)
{
  KERNEL_CALL (syscall_vm_deallocate (task, *(vm_address_t *) arg,
                                      vm_page_size));
  finished = 1;
  thread_terminate (mach_thread_self ());
  FAILURE ("thread_terminate");
}

static void
wire_page (void *arg)
{
  KERNEL_CALL (vm_wire (host_priv (), task, *(vm_address_t *) arg,
                        vm_page_size, VM_PROT_READ));
  finished = 1;
  thread_terminate (mach_thread_self ());
  FAILURE ("thread_terminate");
}

static int
comes (volatile int *flag)
{
  int i;

  for (i = 0; i < PATIENCE && !*flag; i++)
    msleep (50);
  return *flag;
}

/* Wait until the thread which uses up the memory stands still, and has more
   than LEAST pages.  */
static void
wait_for_use_up (unsigned int least)
{
  unsigned int before = 0;
  int still = 0;

  while (still < STILL)
    {
      msleep (50);
      still = touched == before && touched > least ? still + 1 : 0;
      before = touched;
    }
  printf ("no free memory after %u pages\n", touched);
}

static void
test_no_free_memory (void)
{
  static struct object objects[TRIES];
  static struct supply supplies[TRIES];
  static vm_address_t all;
  struct host_basic_info info;
  mach_msg_type_number_t count = HOST_BASIC_INFO_COUNT;
  vm_address_t others[OTHERS];
  struct object *object;
  struct supply *s;
  vm_size_t part;
  int i, try;

  for (i = 0; i < TRIES; i++)
    {
      /* The kernel does not drop a precious page, it gives it to the pager.  */
      new_object (&objects[i], 1);
      s = &supplies[i];
      s->to = &objects[i];
      s->data = new_region ();
      s->size = vm_page_size;
      s->precious = TRUE;
      /* Its first page is there, and with it the object.  The second one is
         what the message is to get.  */
      *(volatile int *) s->data = 1;
      s->data += vm_page_size;
    }
  for (i = 0; i < OTHERS; i++)
    others[i] = new_region ();

  /* The first quarter is an object of its own, to be given back later.  */
  KERNEL_CALL (host_info (mach_host_self (), HOST_BASIC_INFO,
                          (host_info_t) &info, &count));
  part = info.memory_size / vm_page_size / 4 * vm_page_size;
  KERNEL_CALL (syscall_vm_allocate (task, &all, info.memory_size, TRUE));
  KERNEL_CALL (vm_inherit (task, all, part, VM_INHERIT_NONE));

  /* From now on this thread gets memory when the others have to wait.  So would
     threads which it starts after that.  */
  for (i = 0; i < TRIES; i++)
    {
      supplies[i].hold = 1;
      test_thread_start (task, supply, &supplies[i]);
    }
  test_thread_start (task, use_up, &all);
  KERNEL_CALL (thread_wire (host_priv (), mach_thread_self (), TRUE));
  privileged = 1;

  /* A page can become free at any time, and any thread which waits can get it.
     If that is the one which sends, the next one tries.  */
  for (try = 0; try < TRIES; try++)
    {
      wait_for_use_up (part / vm_page_size);
      s = &supplies[try];
      s->hold = 0;
      for (i = 0; i < STILL; i++)
        msleep (50);
      if (!s->done)
        break;
      printf ("there was a page for the message\n");
    }
  ASSERT (try < TRIES, "there is always a page for the message");
  object = s->to;

  KERNEL_CALL (syscall_vm_deallocate (task, s->data - vm_page_size,
                                      2 * vm_page_size));
  for (i = 0; i < OTHERS; i++)
    *(volatile int *) (others[i] + vm_page_size) = MARK;
  enough = 1;
  KERNEL_CALL (syscall_vm_deallocate (task, all, part));

  ASSERT (comes (&s->done), "the thread which sends does not come back");
  printf ("the message was %s\n", s->result == 0 ? "sent" : "not sent");
  if (s->result == 0)
    {
      KERNEL_CALL (memory_object_lock_request (object->control, 0, vm_page_size,
                                               MEMORY_OBJECT_RETURN_ALL, TRUE,
                                               VM_PROT_NO_CHANGE,
                                               MACH_PORT_NULL));
      ASSERT (comes (&object->returned), "the page does not come back");
      ASSERT (object->value != MARK, "the message got a page of other memory");
      ASSERT (object->value == 0, "the message got another page");
    }
}

/* The first page is there, the second one comes late.  Meanwhile another thread
   does CHANGE with the first one.  */
static void
test_pager (struct object *object, struct supply *s, void (*change) (void *))
{
  static vm_address_t data;

  new_object (object, 2);
  new_object (object + 1, 1);
  data = new_region ();
  *(volatile int *) data = 1;
  KERNEL_CALL (syscall_vm_deallocate (task, data + vm_page_size,
                                      vm_page_size));
  map_object (object + 1, data + vm_page_size, 1);
  s->to = object;
  s->data = data;
  s->size = 2 * vm_page_size;
  test_thread_start (task, supply, s);
  ASSERT (comes (&object[1].requests), "nobody asks for the second page");

  finished = 0;
  test_thread_start (task, change, &data);
  msleep (200);
  KERNEL_CALL (memory_object_data_unavailable (object[1].control, 0,
                                               vm_page_size));
  ASSERT (comes (&finished), "the other thread does not come back");
  ASSERT (comes (&s->done), "the thread which sends does not come back");
  printf ("the message was %s\n", s->result == 0 ? "sent" : "not sent");
}

static void
test_removed (void)
{
  static struct object objects[2];
  static struct supply s;

  test_pager (objects, &s, remove_page);
}

static void
test_wired (void)
{
  static struct object objects[2];
  static struct supply s;

  test_pager (objects, &s, wire_page);
}

/* Both pages of the message are the same one.  The first time it has to come
   from the pager.  */
static void
test_same_page (void)
{
  static struct object object, source;
  static struct supply s[2];
  vm_address_t data;
  int i;

  new_object (&object, 2);
  new_object (&source, 1);
  data = new_region ();
  KERNEL_CALL (syscall_vm_deallocate (task, data, 2 * vm_page_size));
  map_object (&source, data, 1);
  map_object (&source, data + vm_page_size, 1);
  for (i = 0; i < 2; i++)
    {
      s[i].to = &object;
      s[i].data = data;
      s[i].size = 2 * vm_page_size;
      test_thread_start (task, supply, &s[i]);
      if (i == 0)
        {
          ASSERT (comes (&source.requests), "nobody asks for the page");
          KERNEL_CALL (memory_object_data_unavailable (source.control, 0,
                                                       vm_page_size));
        }
      ASSERT (comes (&s[i].done), "the thread which sends does not come back");
    }
}

static void
touch (vm_address_t address, int pages)
{
  int i;

  for (i = 0; i < pages; i++)
    *(volatile int *) (address + i * vm_page_size) = 1;
}

static void
test_full_list (void)
{
  static struct object object;
  vm_address_t data = 0;
  vm_size_t half = LIST * vm_page_size;

  new_object (&object, 2 * LIST);
  KERNEL_CALL (syscall_vm_allocate (task, &data, 2 * half, TRUE));
  KERNEL_CALL (vm_inherit (task, data + half, half, VM_INHERIT_NONE));
  touch (data, 2 * LIST);
  KERNEL_CALL (memory_object_data_supply (object.control, 0, data, 2 * half,
                                          FALSE, VM_PROT_NONE, FALSE,
                                          MACH_PORT_NULL));
  KERNEL_CALL (syscall_vm_deallocate (task, data + half, half));
  KERNEL_CALL (syscall_vm_deallocate (task, data, half));
  ASSERT_RET (syscall_vm_allocate (task, &data, 2 * half, FALSE),
              "the memory was removed, but its place is not free");
  KERNEL_CALL (syscall_vm_deallocate (task, data, 2 * half));
}

/* The pages of the first list are there, and the first one of the second list.
   The next one has an error.  */
static void
test_error (void)
{
  static struct object object, source;
  static struct supply s;
  vm_address_t data = 0;
  vm_size_t size = (LIST + 2) * vm_page_size;
  int i, answered = 0;

  new_object (&object, LIST + 2);
  new_object (&source, 1);
  KERNEL_CALL (syscall_vm_allocate (task, &data, size, TRUE));
  touch (data, LIST + 1);
  KERNEL_CALL (syscall_vm_deallocate (task, data + size - vm_page_size,
                                      vm_page_size));
  map_object (&source, data + size - vm_page_size, 1);
  s.to = &object;
  s.data = data;
  s.size = size;
  test_thread_start (task, supply, &s);
  for (i = 0; i < PATIENCE && !s.done; i++)
    {
      if (source.requests > answered)
        {
          answered = source.requests;
          KERNEL_CALL (memory_object_data_error (source.control, 0,
                                                 vm_page_size,
                                                 KERN_MEMORY_ERROR));
        }
      msleep (50);
    }
  printf ("the page was asked for %d times\n", answered);
  ASSERT (answered > 0, "nobody asks for the page");
  ASSERT (s.done, "the thread which sends does not come back");
  KERNEL_CALL (syscall_vm_deallocate (task, data, size));
}

static volatile int stop;
static volatile unsigned int sent, reads;

static void
send_again (void *arg)
{
  struct supply *s = arg;

  while (!stop)
    {
      KERNEL_CALL (memory_object_data_supply (s->to->control, 0, s->data,
                                              s->size, FALSE, VM_PROT_NONE,
                                              FALSE, MACH_PORT_NULL));
      sent++;
    }
  s->done = 1;
  thread_terminate (mach_thread_self ());
  FAILURE ("thread_terminate");
}

/* Read the pages behind those which are sent, each time anew.  */
static void
read_again (void *arg)
{
  struct supply *s = arg;
  vm_address_t data = s->data + s->size;
  int i;

  while (!stop)
    {
      KERNEL_CALL (vm_protect (task, data, s->size, FALSE, VM_PROT_NONE));
      KERNEL_CALL (vm_protect (task, data, s->size, FALSE, VM_PROT_READ));
      for (i = 0; i < LIST / 2; i++, reads++)
        (void) *(volatile int *) (data + i * vm_page_size);
    }
  finished = 1;
  thread_terminate (mach_thread_self ());
  FAILURE ("thread_terminate");
}

static void
test_copied_memory (void)
{
  static struct object object;
  static struct supply s;
  vm_address_t data = 0, copy;
  vm_size_t half = LIST / 2 * vm_page_size;
  mach_msg_type_number_t count;

  new_object (&object, LIST / 2);
  KERNEL_CALL (syscall_vm_allocate (task, &data, 2 * half, TRUE));
  touch (data, LIST);
  KERNEL_CALL (vm_read (task, data, 2 * half, &copy, &count));
  /* Now the copy has an object of its own, with one page, above the other.  */
  touch (copy + 2 * half - vm_page_size, 1);

  s.to = &object;
  s.data = copy;
  s.size = half;
  finished = 0;
  test_thread_start (task, send_again, &s);
  test_thread_start (task, read_again, &s);
  msleep (SENDING);
  stop = 1;
  ASSERT (comes (&s.done), "the thread which sends does not come back");
  ASSERT (comes (&finished), "the thread which reads does not come back");
  printf ("%u messages sent, %u pages read\n", sent, reads);
}

int
main (int argc, char *argv[], int envc, char *envp[])
{
  task = mach_task_self ();
  printf ("more pages than fit into a list:\n");
  test_full_list ();
  printf ("a page with an error:\n");
  test_error ();
  printf ("the memory is removed meanwhile:\n");
  test_removed ();
  printf ("the memory is wired meanwhile:\n");
  test_wired ();
  printf ("the same page twice:\n");
  test_same_page ();
  printf ("memory which was copied:\n");
  test_copied_memory ();
  printf ("while it waits for free memory:\n");
  test_no_free_memory ();
  return 0;
}
