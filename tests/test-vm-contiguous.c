/* A request for contiguous memory fails when there is no block of the size,
   although other memory can be free.  This must be an error for the caller
   also when it is a privileged thread: one which wires itself, as in a driver
   for a disk, or one which such a thread has started.

   Only such a thread is tried here.  An ordinary one would have to wait for its
   next page, as there is nothing that could be paged out.  */

#include <syscalls.h>
#include <testlib.h>

#include <mach/machine/vm_param.h>
#include <mach/vm_statistics.h>

#include <gnumach.user.h>
#include <mach.user.h>
#include <mach_host.user.h>

/* The largest block which the kernel has, and the smallest one which is taken
   here.  What is free in smaller ones is left to the kernel.  */
#define LARGEST		(4 * 1024 * 1024)
#define SMALLEST	(64 * 1024)

/* The most blocks which are taken at a time.  */
#define BLOCKS		4096

#define KERNEL_CALL(call) do {                  \
    kern_return_t kr_ = (call);                 \
    ASSERT_RET (kr_, #call);                    \
  } while (0)

static struct
{
  vm_address_t address;
  vm_size_t size;
} blocks[BLOCKS];
static int count;

static vm_size_t
free_memory (void)
{
  struct vm_statistics statistics;

  KERNEL_CALL (vm_statistics (mach_task_self (), &statistics));
  return (vm_size_t) statistics.free_count * vm_page_size;
}

static kern_return_t
take (vm_size_t size)
{
  rpc_phys_addr_t physical;
  kern_return_t result;

  ASSERT (count < BLOCKS, "more blocks than expected");
  result = vm_allocate_contiguous (host_priv (), mach_task_self (),
                                   &blocks[count].address, &physical, size, 0,
                                   ~(rpc_phys_addr_t) 0, 0);
  if (result == KERN_SUCCESS)
    blocks[count++].size = size;
  return result;
}

static void
give_back (int i)
{
  if (blocks[i].size != 0)
    KERNEL_CALL (vm_deallocate (mach_task_self (), blocks[i].address,
                                blocks[i].size));
  blocks[i].size = 0;
}

static void
give_back_all (void)
{
  while (count > 0)
    give_back (--count);
}

/* Take blocks of SIZE until there is an error.  Return how many there were.  */
static int
take_all (vm_size_t size)
{
  int before = count;
  kern_return_t result;

  do
    result = take (size);
  while (result == KERN_SUCCESS);
  printf ("%d blocks of %d KB, then 0x%x with %d KB free\n", count - before,
          (int) (size / 1024), result, (int) (free_memory () / 1024));
  ASSERT (result == KERN_RESOURCE_SHORTAGE, "another error than expected");
  return count - before;
}

int
main (int argc, char *argv[], int envc, char *envp[])
{
  vm_size_t all = free_memory ();
  vm_address_t page = 0;
  vm_size_t size;
  int i, most;

  KERNEL_CALL (thread_wire (host_priv (), mach_thread_self (), TRUE));

  /* Take most of the memory in halves of a block, and give back every second
     one.  The other half of each block stays in use.  */
  printf ("much memory is free, but not in one piece:\n");
  while (free_memory () > all / 4)
    KERNEL_CALL (take (LARGEST / 2));
  for (i = 0; i < count; i += 2)
    give_back (i);
  take_all (LARGEST);
  ASSERT (free_memory () > all / 4, "the free memory is used up");
  give_back_all ();

  printf ("the memory is used up:\n");
  most = take_all (LARGEST);
  for (size = LARGEST / 2; size >= SMALLEST; size /= 2)
    take_all (size);

  /* A single page is still there.  */
  KERNEL_CALL (vm_allocate (mach_task_self (), &page, vm_page_size, TRUE));
  *(volatile int *) page = 1;

  /* And what is given back can be had again.  */
  give_back_all ();
  ASSERT (take_all (LARGEST) >= most / 2, "the memory did not come back");
  return 0;
}
