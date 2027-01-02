/* Copyright (C) 2016 Free Software Foundation, Inc.
   Contributed by Agustina Arzille <avarzille@riseup.net>, 2016.

   This program is free software; you can redistribute it and/or
   modify it under the terms of the GNU General Public License
   as published by the Free Software Foundation; either
   version 2 of the license, or (at your option) any later version.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public
   License along with this program; if not, see
   <http://www.gnu.org/licenses/>.
*/

#include <kern/ast.h>
#include <kern/gsync.h>
#include <kern/kmutex.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <kern/list.h>
#include <kern/atomic.h>
#include <kern/mach_clock.h>
#include <vm/vm_fault.h>
#include <vm/vm_map.h>
#include <vm/vm_kern.h>
#include <machine/locore.h>

/* An entry in the global hash table. */
struct gsync_hbucket
{
  struct list entries;
  struct kmutex lock;
};

/* A key used to uniquely identify an address that a thread is
 * waiting on. Its members' values depend on whether said
 * address is shared or task-local. Note that different types of keys
 * should never compare equal, since a task map should never have
 * the same address as a VM object. */
union gsync_key
{
  struct
    {
      vm_map_t map;
      vm_offset_t addr;
    } local;

  struct
    {
      vm_object_t obj;
      vm_offset_t off;
    } shared;

  struct
    {
      unsigned long u;
      unsigned long v;
    } any;
};

/* A thread that is blocked on an address with 'gsync_wait'. */
struct gsync_waiter
{
  struct list link;
  union gsync_key key;
  /* The bucket whose list the waiter is on.  Only 'gsync_requeue' moves a
   * waiter, holding the locks of both buckets. */
  struct gsync_hbucket *hbp;
};

/* Needed data for temporary mappings. */
struct vm_args
{
  vm_object_t obj;
  vm_offset_t off;
};

/* How the kernel gets at the word of a wait or a wake. All tasks share the
 * buckets, and we keep the task's map locked while we work with one. So we
 * must not wait for a page then: its pager may need the same bucket or never
 * answer, and the fault would lock the map a second time, which waits for ever
 * if another thread has asked for the write lock in between. The word is only
 * accessed if that does not fault. If it does, we unlock everything, bring the
 * page in, and look the address up again. */
struct gsync_word
{
  /* The map in which to fault, and the address there. For the current task
   * these are its own. The memory of another task is mapped into the kernel
   * for as long as the call lasts. */
  vm_map_t map;
  vm_offset_t addr;
  vm_prot_t prot;
  /* What the temporary mapping shows, if there is one. The mapping has a
   * reference to the object. */
  struct vm_args va;
  /* Whether 'thread_abort' ends the attempts. */
  boolean_t interruptible;
  unsigned int attempts;
};

#define GSYNC_NBUCKETS   512
static struct gsync_hbucket gsync_buckets[GSYNC_NBUCKETS];

void gsync_setup (void)
{
  int i;
  for (i = 0; i < GSYNC_NBUCKETS; ++i)
    {
      list_init (&gsync_buckets[i].entries);
      kmutex_init (&gsync_buckets[i].lock);
    }
}

/* Convenience comparison functions for gsync_key's. */

static inline int
gsync_key_eq (const union gsync_key *lp,
  const union gsync_key *rp)
{
  return (lp->any.u == rp->any.u && lp->any.v == rp->any.v);
}

static inline int
gsync_key_lt (const union gsync_key *lp,
  const union gsync_key *rp)
{
  return (lp->any.u < rp->any.u ||
    (lp->any.u == rp->any.u && lp->any.v < rp->any.v));
}

#define MIX2_LL(x, y)   ((((x) << 5) | ((x) >> 27)) ^ (y))

static inline unsigned int
gsync_key_hash (const union gsync_key *keyp)
{
  unsigned int ret = sizeof (void *);
#ifndef __LP64__
  ret = MIX2_LL (ret, keyp->any.u);
  ret = MIX2_LL (ret, keyp->any.v);
#else
  ret = MIX2_LL (ret, keyp->any.u & ~0U);
  ret = MIX2_LL (ret, keyp->any.u >> 32);
  ret = MIX2_LL (ret, keyp->any.v & ~0U);
  ret = MIX2_LL (ret, keyp->any.v >> 32);
#endif
  return (ret);
}

/* Perform a VM lookup for the address in the map. The FLAGS
 * parameter is used to specify some attributes for the address,
 * such as protection. Place the corresponding VM object/offset pair
 * in VAP. Returns 0 if successful, -1 otherwise. */
static int
probe_address (vm_map_t map, vm_offset_t addr,
  int flags, struct vm_args *vap)
{
  vm_prot_t prot = VM_PROT_READ |
    ((flags & GSYNC_MUTATE) ? VM_PROT_WRITE : 0);
  vm_map_version_t ver;
  vm_prot_t rprot;
  boolean_t wired_p;

  if (vm_map_lookup (&map, addr, prot, TRUE, &ver,
      &vap->obj, &vap->off, &rprot, &wired_p) != KERN_SUCCESS)
    return (-1);
  else if ((rprot & prot) != prot)
    {
      vm_map_unlock_read (map);
      vm_object_unlock (vap->obj);
      return (-1);
    }

  return (0);
}

/* Initialize the key with its needed members, depending on whether the
 * address is local or shared. Also stores the VM object and offset inside
 * the argument VAP for future use. */
static int
gsync_prepare_key (task_t task, vm_offset_t addr, int flags,
  union gsync_key *keyp, struct vm_args *vap)
{
  if (probe_address (task->map, addr, flags, vap) < 0)
    return (-1);
  else if (flags & GSYNC_SHARED)
    {
      /* For a shared address, we need the VM object
       * and offset as the keys. */
      keyp->shared.obj = vap->obj;
      keyp->shared.off = vap->off;
    }
  else
    {
      /* Task-local address. The keys are the task's map and
       * the virtual address itself. */
      keyp->local.map = task->map;
      keyp->local.addr = addr;
    }

  return ((int)(gsync_key_hash (keyp) % GSYNC_NBUCKETS));
}

static inline struct gsync_waiter*
node_to_waiter (struct list *nodep)
{
  return (list_entry (nodep, struct gsync_waiter, link));
}

static inline struct list*
gsync_find_key (const struct list *entries,
  const union gsync_key *keyp, int *exactp)
{
  /* Look for a key that matches. We take advantage of the fact
   * that the entries are sorted to break out of the loop as
   * early as possible. */
  struct list *runp;
  list_for_each (entries, runp)
    {
      struct gsync_waiter *p = node_to_waiter (runp);
      if (gsync_key_lt (keyp, &p->key))
        break;
      else if (gsync_key_eq (keyp, &p->key))
        {
          if (exactp != 0)
            *exactp = 1;
          break;
        }
    }

  return (runp);
}

/* Create a temporary mapping in the kernel.*/
static inline vm_offset_t
temp_mapping (struct vm_args *vap, vm_offset_t addr, vm_prot_t prot)
{
  vm_offset_t paddr = VM_MIN_KERNEL_ADDRESS;
  /* Adjust the offset for addresses that aren't page-aligned. */
  vm_offset_t off = vap->off - (addr - trunc_page (addr));

  if (vm_map_enter (kernel_map, &paddr, PAGE_SIZE,
      0, TRUE, vap->obj, off, FALSE, prot, VM_PROT_ALL,
      VM_INHERIT_DEFAULT) != KERN_SUCCESS)
    paddr = 0;

  return (paddr);
}

static void
gsync_word_init (struct gsync_word *wp, task_t task, vm_offset_t addr,
  vm_prot_t prot, boolean_t interruptible)
{
  wp->map = task == current_task () ? task->map : kernel_map;
  wp->addr = addr;
  wp->prot = prot;
  wp->va.obj = VM_OBJECT_NULL;
  wp->va.off = 0;
  wp->interruptible = interruptible;
  wp->attempts = 0;
}

/* Remove the temporary mapping, if there is one. */
static void
gsync_word_unmap (struct gsync_word *wp)
{
  if (wp->va.obj == VM_OBJECT_NULL)
    return;

  /* Note that the call to 'vm_map_remove' will unreference
   * the VM object, so we don't have to do it ourselves.  Remove
   * the whole page: a part of it would leave the rest of the
   * mapping, and its references to the object, behind. */
  vm_offset_t page = trunc_page (wp->addr);
  vm_map_remove (kernel_map, page, page + PAGE_SIZE);
  wp->va.obj = VM_OBJECT_NULL;
}

/* Called whenever an address has to be looked up again. That rarely happens
 * more than twice, but the page can be taken away each time. We may not have
 * slept in between, so let others run. */
static void
gsync_word_retry (struct gsync_word *wp)
{
  if (++wp->attempts > 2)
    thread_block (thread_no_continuation);
}

/* Whether to give up on the word, because somebody halts this thread. */
static boolean_t
gsync_word_cancelled (const struct gsync_word *wp)
{
  thread_t self = current_thread ();
  return (thread_should_halt (self) && (wp->interruptible || !self->active));
}

/* Bring in the page of ADDR, which is the address in WP or the one of the
 * second word. No locks may be held. */
static kern_return_t
gsync_word_fault (struct gsync_word *wp, vm_offset_t addr)
{
  gsync_word_retry (wp);
  if (vm_fault (wp->map, trunc_page (addr), wp->prot, FALSE, FALSE,
      vm_fault_no_continuation) != KERN_SUCCESS)
    return (KERN_INVALID_ADDRESS);

  /* A fault which was interrupted counts as a success as well. */
  return (gsync_word_cancelled (wp) ? KERN_INTERRUPTED : KERN_SUCCESS);
}

/* Look up an address with 'gsync_prepare_key', and store the bucket in
 * BUCKETP. If WP is not null, it leads to the word at the address afterwards.
 * The task's map is locked for reading if and only if this succeeds. */
static kern_return_t
gsync_prepare_word (task_t task, vm_offset_t addr, int flags,
  union gsync_key *keyp, struct gsync_word *wp, int *bucketp)
{
  while (1)
    {
      struct vm_args va;
      int bucket = gsync_prepare_key (task, addr, flags, keyp, &va);

      if (bucket < 0)
        return (KERN_INVALID_ADDRESS);
      else if (wp == 0 || wp->map != kernel_map ||
          (wp->va.obj == va.obj && wp->va.off == va.off))
        {
          vm_object_unlock (va.obj);
          *bucketp = bucket;
          return (KERN_SUCCESS);
        }

      /* There is no temporary mapping yet, or other memory is at the address
       * by now. Creating one can sleep, so we must not hold any locks. To
       * prevent the object from going away, we add a reference to it, which
       * the mapping takes over. */
      vm_object_reference_locked (va.obj);
      vm_object_unlock (va.obj);
      vm_map_unlock_read (task->map);
      gsync_word_unmap (wp);

      vm_offset_t page = temp_mapping (&va, addr, wp->prot);
      if (unlikely (page == 0))
        {
          /* Make sure to remove the reference we added. */
          vm_object_deallocate (va.obj);
          return (KERN_MEMORY_FAILURE);
        }

      wp->addr = page + (addr & (PAGE_SIZE - 1));
      wp->va = va;

      gsync_word_retry (wp);
      if (gsync_word_cancelled (wp))
        return (KERN_INTERRUPTED);
    }
}

/* Lock and return the bucket which holds W. */
static struct gsync_hbucket*
gsync_lock_waiter (struct gsync_waiter *w)
{
  while (1)
    {
      struct gsync_hbucket *hbp = atomic_load (&w->hbp);
      kmutex_lock (&hbp->lock, FALSE);
      /* A requeue may have moved the waiter while we slept for the lock. */
      if (atomic_load (&w->hbp) == hbp)
        return (hbp);
      kmutex_unlock (&hbp->lock);
    }
}

kern_return_t gsync_wait (task_t task, vm_offset_t addr,
  unsigned int lo, unsigned int hi, natural_t msec, int flags)
{
  /* Re-check the word periodically instead of sleeping until
     woken: the waker can lose its wake RPC between mutating
     the word and gsync_wake (fault, cancel, suspend, longjmp),
     leaving waiters asleep forever on a word that has already
     changed.  On recheck, a changed word returns
     KERN_INVALID_ARGUMENT (callers re-examine it); an unchanged
     timed wait still ends in KERN_TIMEDOUT at its deadline.
     Untimed rechecks double 50 ms to 1 s.  Timed slices are
     charged against an absolute elapsed_ticks deadline; see
     the arm site for the set_timeout +1 accounting.  The current
     tick has partly passed, so it does not count towards the time
     to wait: the deadline is one tick later.  A timeout of zero
     still returns at once. */
  const natural_t recheck_ticks =
    convert_ipc_timeout_to_ticks (50);
  const natural_t recheck_max_ticks =
    convert_ipc_timeout_to_ticks (1000);
  boolean_t timed = (flags & GSYNC_TIMED) != 0;
  unsigned long deadline = timed
    ? elapsed_ticks + convert_ipc_timeout_to_ticks (msec) + (msec != 0)
    : 0;
  natural_t next_recheck_ticks = recheck_ticks;

  if (task == 0)
    return (KERN_INVALID_TASK);
  else if (addr % sizeof (int) != 0)
    return (KERN_INVALID_ADDRESS);
  else if ((flags & GSYNC_QUAD) && addr + 4 >= vm_map_max (task->map))
    /* The second word is outside of the address space. */
    return (KERN_INVALID_ADDRESS);
  else if ((flags & GSYNC_QUAD) && task != current_task () &&
      trunc_page (addr) != trunc_page (addr + 4))
    /* We only map one page of another task. */
    return (KERN_INVALID_ADDRESS);

  struct gsync_word word;
  gsync_word_init (&word, task, addr, VM_PROT_READ, TRUE);

again:
  ;
  struct gsync_waiter w;
  int bucket;
  kern_return_t ret = gsync_prepare_word (task, addr, flags, &w.key,
    &word, &bucket);

  if (ret != KERN_SUCCESS)
    goto out;

  struct gsync_hbucket *hbp = gsync_buckets + bucket;
  kmutex_lock (&hbp->lock, FALSE);

  /* Before doing any work, check that the expected value(s)
   * match the contents of the address. Otherwise, the waiting
   * thread could potentially miss a wakeup. */

  unsigned int value[2] = { lo, hi };
  vm_offset_t missing = word.addr;
  boolean_t loaded = !load_nofault ((const unsigned int *) missing,
    &value[0]);

  if (loaded && (flags & GSYNC_QUAD))
    {
      missing += 4;
      loaded = !load_nofault ((const unsigned int *) missing, &value[1]);
    }

  /* Done with the task's map. */
  vm_map_unlock_read (task->map);

  if (unlikely (! loaded))
    {
      kmutex_unlock (&hbp->lock);
      ret = gsync_word_fault (&word, missing);
      if (ret != KERN_SUCCESS)
        goto out;
      goto again;
    }

  if (value[0] != lo || value[1] != hi)
    {
      kmutex_unlock (&hbp->lock);
      ret = KERN_INVALID_ARGUMENT;
      goto out;
    }

  /* Look for the first entry in the hash bucket that
   * compares strictly greater than this waiter. */
  struct list *runp;
  list_for_each (&hbp->entries, runp)
    if (gsync_key_lt (&w.key, &node_to_waiter(runp)->key))
      break;

  /* Finally, add ourselves to the list and go to sleep. */
  list_add (runp->prev, runp, &w.link);
  w.hbp = hbp;
  /* A requeue changes the key of a waiter it moves. */
  const union gsync_key key = w.key;

  natural_t sub_ticks = timed ? recheck_ticks : next_recheck_ticks;

  if (timed)
    {
      /* Signed: a passed deadline reads exhausted, not huge. */
      long remaining = (long) (deadline - elapsed_ticks);

      if (remaining <= 0)
        {
          /* Budget spent re-probing: real timeout. */
          list_remove (&w.link);
          kmutex_unlock (&hbp->lock);
          ret = KERN_TIMEDOUT;
          goto out;
        }
      if ((unsigned long) remaining < sub_ticks)
        sub_ticks = (natural_t) remaining;
    }
  /* Sleep on an event only this waiter has, so that a waker can reach
     us while we wait for it and at no other time.  Once the wait is
     over, the thread may sleep again, for the bucket lock. */
  assert_wait ((event_t) &w, TRUE);
  /* set_timeout adds +1 per arm; arm a tick short so slices
     sum to the budget/deadline (sub_ticks >= 1 here). */
  thread_set_timeout (sub_ticks - 1);

  kmutex_unlock (&hbp->lock);

  int result;
  ret = KERN_SUCCESS;
  boolean_t moved = FALSE;
  while (1)
    {
      thread_block (thread_no_continuation);

      /* We're back.  Read the outcome now: taking the lock below can sleep,
         which overwrites it. */
      result = current_thread()->wait_result;
      if (result == THREAD_AWAKENED)
        break;

      /* We were interrupted or timed out. */
      hbp = gsync_lock_waiter (&w);
      if (list_node_unlinked (&w.link))
        {
          /* A waker took us off the list first and has spent its wake
             on us, so report that. */
          result = THREAD_AWAKENED;
          kmutex_unlock (&hbp->lock);
          break;
        }

      moved = !gsync_key_eq (&w.key, &key);
      if (result == THREAD_TIMED_OUT && moved)
        {
          /* A requeue moved us to another address.  There is no value to
             check there, so go on waiting until woken or out of time.  One
             tick more: after the tick was stopped, elapsed_ticks can count
             one that began before the wait. */
          long remaining = timed ? (long) (deadline + 1 - elapsed_ticks) : 0;
          if (!timed || remaining > 0)
            {
              assert_wait ((event_t) &w, TRUE);
              if (timed)
                thread_set_timeout (remaining - 1);
              kmutex_unlock (&hbp->lock);
              continue;
            }
        }

      list_remove (&w.link);
      kmutex_unlock (&hbp->lock);
      break;
    }

  if (result != THREAD_AWAKENED)
    {
      if (result == THREAD_TIMED_OUT && !moved)
        {
          /* Slice expired: re-read the word and re-sleep, unless
             timed out for real (deadline check at arm time). */
          if (!timed
              && next_recheck_ticks < recheck_max_ticks)
            {
              next_recheck_ticks *= 2;
              if (next_recheck_ticks > recheck_max_ticks)
                next_recheck_ticks = recheck_max_ticks;
            }
          goto again;
        }

      /* Map the error code. */
      ret = result == THREAD_INTERRUPTED ? KERN_INTERRUPTED : KERN_TIMEDOUT;
    }

out:
  gsync_word_unmap (&word);
  return (ret);
}

/* Remove a waiter from the queue, wake it up, and
 * return the next node. */
static inline struct list*
dequeue_waiter (struct list *nodep)
{
  struct list *nextp = list_next (nodep);
  struct gsync_waiter *w = node_to_waiter (nodep);
  list_remove (nodep);
  list_node_init (nodep);
  /* Wakes the waiter only if it still sleeps in gsync_wait; if its wait
     is over already, it finds itself off the list instead. */
  thread_wakeup_one ((event_t) w);
  return (nextp);
}

kern_return_t gsync_wake (task_t task,
  vm_offset_t addr, unsigned int val, int flags)
{
  if (task == 0)
    return (KERN_INVALID_TASK);
  else if (addr % sizeof (int) != 0)
    return (KERN_INVALID_ADDRESS);

  /* 'thread_abort' does not end the attempts to store the value. The caller
   * would not learn that neither the store nor the wake has happened. */
  boolean_t mutate = (flags & GSYNC_MUTATE) != 0;
  struct gsync_word word;
  gsync_word_init (&word, task, addr, VM_PROT_READ | VM_PROT_WRITE, FALSE);

again:
  ;
  union gsync_key key;
  int bucket;
  kern_return_t ret = gsync_prepare_word (task, addr, flags, &key,
    mutate ? &word : 0, &bucket);

  if (ret != KERN_SUCCESS)
    goto out;

  struct gsync_hbucket *hbp = gsync_buckets + bucket;

  kmutex_lock (&hbp->lock, FALSE);

  /* Set the contents of the address to the specified value,
   * even if we don't end up waking any threads. Note that
   * the buckets' simple locks give us atomicity. */
  boolean_t stored = !mutate ||
    !store_nofault (val, (unsigned int *) word.addr);

  vm_map_unlock_read (task->map);

  if (unlikely (! stored))
    {
      kmutex_unlock (&hbp->lock);
      ret = gsync_word_fault (&word, word.addr);
      if (ret != KERN_SUCCESS)
        goto out;
      goto again;
    }

  ret = KERN_INVALID_ARGUMENT;
  int found = 0;
  struct list *runp = gsync_find_key (&hbp->entries, &key, &found);
  if (found)
    {
      do
        runp = dequeue_waiter (runp);
      while ((flags & GSYNC_BROADCAST) &&
        !list_end (&hbp->entries, runp) &&
        gsync_key_eq (&node_to_waiter(runp)->key, &key));

      ret = KERN_SUCCESS;
    }

  kmutex_unlock (&hbp->lock);

out:
  gsync_word_unmap (&word);
  return (ret);
}

kern_return_t gsync_requeue (task_t task, vm_offset_t src,
  vm_offset_t dst, boolean_t wake_one, int flags)
{
  if (task == 0)
    return (KERN_INVALID_TASK);
  else if (src % sizeof (int) != 0 || dst % sizeof (int) != 0)
    return (KERN_INVALID_ADDRESS);

  union gsync_key src_k, dst_k;
  struct vm_args va;

  int src_bkt = gsync_prepare_key (task, src, flags, &src_k, &va);
  if (src_bkt < 0)
    return (KERN_INVALID_ADDRESS);
  vm_map_unlock_read (task->map);

  /* Unlock the VM object before the second lookup. */
  vm_object_unlock (va.obj);

  int dst_bkt = gsync_prepare_key (task, dst, flags, &dst_k, &va);
  if (dst_bkt < 0)
    return (KERN_INVALID_ADDRESS);
  vm_map_unlock_read (task->map);

  /* We never create any temporary mappings in 'requeue', so we
   * can unlock the VM object right now. */
  vm_object_unlock (va.obj);

  /* If we're asked to unconditionally wake up a waiter, then
   * we need to remove a maximum of two threads from the queue. */
  unsigned int nw = 1 + (wake_one != 0);
  struct gsync_hbucket *bp1 = gsync_buckets + src_bkt;
  struct gsync_hbucket *bp2 = gsync_buckets + dst_bkt;

  /* Acquire the locks in order, to prevent any potential deadlock. */
  if (bp1 == bp2)
    kmutex_lock (&bp1->lock, FALSE);
  else if ((unsigned long)bp1 < (unsigned long)bp2)
    {
      kmutex_lock (&bp1->lock, FALSE);
      kmutex_lock (&bp2->lock, FALSE);
    }
  else
    {
      kmutex_lock (&bp2->lock, FALSE);
      kmutex_lock (&bp1->lock, FALSE);
    }

  kern_return_t ret = KERN_SUCCESS;
  int exact = 0;
  struct list *inp = gsync_find_key (&bp1->entries, &src_k, &exact);

  if (! exact)
    /* There are no waiters in the source queue. */
    ret = KERN_INVALID_ARGUMENT;
  else
    {
      /* Take the waiters off the source queue before putting them on the
       * destination one, which can be the same. */
      struct list moved;
      list_init (&moved);

      do
        {
          struct list *nextp = list_next (inp);
          list_remove (inp);
          list_insert_tail (&moved, inp);
          inp = nextp;
        }
      while (((flags & GSYNC_BROADCAST) || --nw != 0) &&
        !list_end (&bp1->entries, inp) &&
        gsync_key_eq (&node_to_waiter(inp)->key, &src_k));

      if (wake_one)
        (void)dequeue_waiter (list_first (&moved));

      /* Put them after the waiters already at the destination. */
      struct list *outp;
      list_for_each (&bp2->entries, outp)
        if (gsync_key_lt (&dst_k, &node_to_waiter(outp)->key))
          break;

      while (!list_empty (&moved))
        {
          struct list *nodep = list_first (&moved);
          struct gsync_waiter *w = node_to_waiter (nodep);
          list_remove (nodep);
          w->key = dst_k;
          atomic_store (&w->hbp, bp2);
          list_add (outp->prev, outp, nodep);
        }
    }

  /* Release the locks and we're done.*/
  kmutex_unlock (&bp1->lock);
  if (bp1 != bp2)
    kmutex_unlock (&bp2->lock);

  return (ret);
}

