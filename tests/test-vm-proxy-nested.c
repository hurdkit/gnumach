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

/* A proxy can be made for another proxy.  It must not allow more than that
   one does.  Each case says what it found; the test fails if one of them went
   wrong.  */

#include <syscalls.h>
#include <testlib.h>

#include <mach/machine/vm_param.h>
#include <mach/mach_types.h>
#include <mach/message.h>
#include <mach/std_types.h>

#include <mach.user.h>
#include <mach4.user.h>
#include <mach_port.user.h>

#define RW (VM_PROT_READ | VM_PROT_WRITE)
#define PAGES(n) ((n) * vm_page_size)

/* In a case: give up on it when a call fails or a condition is not met.  */
#define CALL(call) do {                                         \
    kern_return_t kr_ = (call);                                 \
    if (kr_ != KERN_SUCCESS)                                    \
      {                                                         \
        printf ("%s: %s\n", #call, e2s (kr_));                  \
        return "a call failed";                                 \
      }                                                         \
  } while (0)

#define EXPECT(cond, what) do {                                 \
    if (!(cond))                                                \
      return what;                                              \
  } while (0)

/* A port of our own can be a memory object, as long as nobody touches the
   mappings.  The messages for it can wait.  */
static mach_port_t object;

static kern_return_t
create_proxy (mach_port_t from, vm_prot_t prot, rpc_vm_offset_t start,
              rpc_vm_size_t len, mach_port_t *proxy)
{
  rpc_vm_offset_t offset = 0;

  return memory_object_create_proxy (mach_task_self (), prot, &from,
                                     from == object ? MACH_MSG_TYPE_MAKE_SEND
                                     : MACH_MSG_TYPE_COPY_SEND, 1,
                                     &offset, 1, &start, 1, &len, 1, proxy);
}

/* Map PAGES pages from page FIRST of a proxy with all access it gives, and
   return that and the page of the object where the mapping starts.  */
static kern_return_t
map_proxy (mach_port_t proxy, unsigned int first, unsigned int pages,
           vm_prot_t *prot, unsigned int *page)
{
  vm_address_t addr = 0;
  vm_size_t size;
  vm_prot_t max;
  vm_inherit_t inherit;
  boolean_t shared;
  mach_port_t name;
  vm_offset_t offset;
  kern_return_t kr;

  kr = vm_map (mach_task_self (), &addr, PAGES (pages), 0, TRUE, proxy,
               PAGES (first), FALSE, VM_PROT_ALL, VM_PROT_ALL,
               VM_INHERIT_NONE);
  if (kr != KERN_SUCCESS)
    return kr;
  ASSERT_RET (vm_region (mach_task_self (), &addr, &size, prot, &max, &inherit,
                         &shared, &name, &offset), "vm_region");
  *prot |= max;
  *page = offset / vm_page_size;
  ASSERT_RET (vm_deallocate (mach_task_self (), addr, PAGES (pages)),
              "vm_deallocate");
  return KERN_SUCCESS;
}

static const char *
protection (void)
{
  mach_port_t inner, middle, outer;
  vm_prot_t prot;
  unsigned int page;

  CALL (create_proxy (object, VM_PROT_READ, 0, PAGES (4), &inner));
  CALL (map_proxy (inner, 0, 4, &prot, &page));
  EXPECT (prot == VM_PROT_READ, "a single proxy allows more than it should");
  CALL (create_proxy (inner, RW, 0, PAGES (4), &outer));
  CALL (map_proxy (outer, 0, 4, &prot, &page));
  EXPECT (prot == VM_PROT_READ, "it allows more than the inner one");

  CALL (create_proxy (object, RW, 0, PAGES (4), &inner));
  CALL (create_proxy (inner, VM_PROT_READ | VM_PROT_EXECUTE, 0, PAGES (4),
                      &middle));
  CALL (create_proxy (middle, VM_PROT_ALL, 0, PAGES (4), &outer));
  CALL (map_proxy (outer, 0, 4, &prot, &page));
  EXPECT (prot == VM_PROT_READ, "it allows more than all of them");
  return 0;
}

static const char *
range (void)
{
  mach_port_t inner, outer;
  vm_prot_t prot;
  unsigned int page;

  CALL (create_proxy (object, RW, PAGES (2), PAGES (4), &inner));
  CALL (create_proxy (inner, RW, PAGES (1), PAGES (8), &outer));
  CALL (map_proxy (outer, 0, 3, &prot, &page));
  EXPECT (page == 3 && prot == RW, "it starts at a wrong page");
  CALL (map_proxy (outer, 2, 1, &prot, &page));
  EXPECT (page == 5, "an offset leads to a wrong page");
  EXPECT (map_proxy (outer, 0, 4, &prot, &page) == KERN_INVALID_ARGUMENT,
          "it is longer than the inner one");

  CALL (create_proxy (inner, RW, PAGES (1), PAGES (1), &outer));
  EXPECT (map_proxy (outer, 0, 2, &prot, &page) == KERN_INVALID_ARGUMENT,
          "it is longer than it should be");
  CALL (create_proxy (inner, RW, PAGES (5), PAGES (1), &outer));
  EXPECT (map_proxy (outer, 0, 1, &prot, &page) == KERN_INVALID_ARGUMENT,
          "it starts after the end of the inner one");
  return 0;
}

static const char *
inner_gone (void)
{
  mach_port_t inner, outer;
  vm_prot_t prot;
  unsigned int page;

  CALL (create_proxy (object, RW, PAGES (1), PAGES (4), &inner));
  CALL (create_proxy (inner, RW, PAGES (1), PAGES (1), &outer));
  CALL (mach_port_deallocate (mach_task_self (), inner));
  CALL (map_proxy (outer, 0, 1, &prot, &page));
  EXPECT (page == 2 && prot == RW, "it shows something else");
  CALL (mach_port_deallocate (mach_task_self (), outer));
  return 0;
}

/* Each proxy holds the only right to the one before.  */
static const char *
many (void)
{
  mach_port_t proxy, next;
  int i;

  CALL (create_proxy (object, RW, 0, PAGES (1), &proxy));
  for (i = 0; i < 1000; i++)
    {
      CALL (create_proxy (proxy, RW, 0, PAGES (1), &next));
      CALL (mach_port_deallocate (mach_task_self (), proxy));
      proxy = next;
    }
  CALL (mach_port_deallocate (mach_task_self (), proxy));
  return 0;
}

static const struct
{
  const char *name;
  const char *(*run) (void);
} cases[] =
{
  { "protection", protection },
  { "range", range },
  { "inner proxy gone", inner_gone },
  /* The last one, because a kernel which gets it wrong crashes.  */
  { "many proxies", many },
};

int
main (int argc, char *argv[], int envc, char *envp[])
{
  const char *wrong;
  unsigned int i, failures = 0;

  ASSERT_RET (mach_port_allocate (mach_task_self (), MACH_PORT_RIGHT_RECEIVE,
                                  &object), "mach_port_allocate");

  for (i = 0; i < sizeof cases / sizeof cases[0]; i++)
    {
      printf ("proxy, %s: ", cases[i].name);
      wrong = cases[i].run ();
      printf ("%s\n", wrong ? wrong : "right");
      if (wrong)
        failures++;
    }
  ASSERT (failures == 0, "a proxy of a proxy allowed too much");
  return 0;
}
