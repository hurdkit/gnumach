/*
 * Copyright (C) 2020 Free Software Foundation, Inc
 * Parts from Shantanu Goel
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2, or (at your option)
 * any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, 675 Mass Ave, Cambridge, MA 02139, USA.
 */

#include <i386/irq.h>
#include <device/intr.h>
#include <mach/kern_return.h>
#include <kern/queue.h>
#include <kern/assert.h>
#include <machine/spl.h>

extern queue_head_t main_intr_queue;

/* Each array elem fits in a cache line */
struct nested_irq {
  simple_lock_irq_data_t irq_lock; /* Protects ndisabled */
  int32_t ndisabled;
  uint32_t unused[14];
} __attribute__((packed)) nested_irqs[NINTR];

static void
irq_eoi (struct irqdev *dev, int id)
{
#ifdef APIC
  /* ioapic_irq_eoi itself keeps the pin masked for as long as a disable
   * count is held: the EOI of an old IOAPIC rewrites the route entry,
   * which would otherwise undo the shared irq masking and let a still
   * asserted level line re-fire out of the EOI (see ioapic_irq_eoi). */
  ioapic_irq_eoi (dev->irq[id]);
#endif
}

void
init_irqs (void)
{
  int i;

  for (i = 0; i < NINTR; i++)
    {
      simple_lock_init_irq(&nested_irqs[i].irq_lock);
      nested_irqs[i].ndisabled = 0;
    }
}

void
__disable_irq (irq_t irq_nr)
{
  spl_t s;
  assert (irq_nr < NINTR);
  struct nested_irq *nirq = &nested_irqs[irq_nr];

  s = simple_lock_irq(&nirq->irq_lock);

  nirq->ndisabled++;
  assert (nirq->ndisabled > 0);
  if (nirq->ndisabled == 1)
    mask_irq (irq_nr);

  simple_unlock_irq(s, &nirq->irq_lock);
}

void
__enable_irq (irq_t irq_nr)
{
  spl_t s;
  assert (irq_nr < NINTR);
  struct nested_irq *nirq = &nested_irqs[irq_nr];

  s = simple_lock_irq(&nirq->irq_lock);

  assert (nirq->ndisabled > 0);
  nirq->ndisabled--;
  if (nirq->ndisabled == 0)
    unmask_irq (irq_nr);

  simple_unlock_irq(s, &nirq->irq_lock);
}

/* Unmask the line, unless a __disable_irq is outstanding on it: a driver
 * which shares the line holds an unacknowledged interrupt, and a level
 * line which its device still asserts would interrupt for ever.  */
void
irq_unmask_unless_disabled (irq_t irq)
{
  spl_t s;
  struct nested_irq *nirq = &nested_irqs[irq];

  assert (irq < NINTR);
  s = simple_lock_irq(&nirq->irq_lock);
  if (nirq->ndisabled == 0)
    unmask_irq (irq);
  simple_unlock_irq(s, &nirq->irq_lock);
}

/* True while at least one __disable_irq is outstanding on the line: an
 * entry holds an unacknowledged interrupt or a dead entry has not been
 * reaped yet. The EOI path (ioapic_irq_eoi) must keep the pin masked for
 * as long as this holds, or a still asserted level line re-fires out of
 * the EOI and livelocks the cpu. Takes only the per-irq lock, and is
 * never called while holding ioapic_lock: mask_irq/unmask_irq nest the
 * locks the other way round (per-irq lock, then ioapic_lock). */
int
irq_disable_count_held (irq_t irq)
{
  spl_t s;
  int held;
  struct nested_irq *nirq = &nested_irqs[irq];

  assert (irq < NINTR);
  s = simple_lock_irq(&nirq->irq_lock);
  held = nirq->ndisabled > 0;
  simple_unlock_irq(s, &nirq->irq_lock);
  return held;
}

struct irqdev irqtab = {
  "irq", irq_eoi, &main_intr_queue, 0,
#ifdef APIC
  {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23,
  24, 25, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 37, 38, 39, 40, 41, 42, 43,
  44, 45, 46, 47, 48, 49, 50, 51, 52, 53, 54, 55, 56, 57, 58, 59, 60, 61, 62, 63},
#else
  {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15},
#endif
};

