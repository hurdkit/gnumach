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
 * The time since boot, which the kernel counts in clock ticks, must go no
 * faster than the counter of the HPET, which runs by itself.  A tick which
 * comes twice, or one too many where the tick is put back after an idle time,
 * makes every wait end early, and nothing which is timed by the same ticks can
 * see it.
 */

#include <syscalls.h>
#include <testlib.h>

#include <mach/std_types.h>
#include <mach/mach_types.h>
#include <mach/vm_prot.h>
#include <mach/machine/vm_param.h>
#include <device/device_types.h>

#include <device.user.h>
#include <gnumach.user.h>
#include <mach.user.h>
#include <mach_port.user.h>
#include <mach_host.user.h>

/* Where a PC has its HPET, and the registers of it, as words.  */
#define HPET_ADDRESS 0xfed00000
#define HPET_PERIOD  (0x004 / 4)	/* of the counter, in fs */
#define HPET_CONFIG  (0x010 / 4)
#define HPET_ENABLE  1
#define HPET_COUNTER (0x0f0 / 4)

/* How much faster than the HPET the clock may seem to go, in per cent.  Too
   slow is no failure: ticks are lost where the host of the machine is
   loaded.  */
#define FAST_PERCENT 5

static volatile uint32_t *hpet;
static uint32_t period;

/* NULL, or why the clock cannot be measured.  */
static const char *map_hpet(void)
{
  mach_port_t device, pager;
  vm_address_t address = 0;

  if (device_open(device_priv(), D_READ | D_WRITE, "mem", &device))
    return "the memory device cannot be opened";
  if (device_map(device, VM_PROT_READ | VM_PROT_WRITE, HPET_ADDRESS,
                 vm_page_size, &pager, 0))
    return "the memory device cannot be mapped";
  if (vm_map(mach_task_self(), &address, vm_page_size, 0, 1, pager, 0, 0,
             VM_PROT_READ | VM_PROT_WRITE, VM_PROT_READ | VM_PROT_WRITE,
             VM_INHERIT_NONE))
    return "the memory object cannot be mapped";
  hpet = (volatile uint32_t *)address;

  /* The period of an HPET is at most 100 ns, and none is below 1 ns.  */
  period = hpet[HPET_PERIOD];
  if (period < 1000000 || period > 100000000)
    return "there is no HPET";
  /* A kernel which has a clock of its hypervisor leaves it stopped.  */
  if (!(hpet[HPET_CONFIG] & HPET_ENABLE))
    hpet[HPET_CONFIG] |= HPET_ENABLE;
  return NULL;
}

/* In microseconds.  It wraps around, which does not matter for a
   difference.  */
static uint32_t uptime(void)
{
  time_value64_t t;
  int err = host_get_uptime64(mach_host_self(), &t);

  ASSERT_RET(err, "host_get_uptime64");
  return (uint32_t)t.seconds * 1000000 + (uint32_t)t.nanoseconds / 1000;
}

/* Sleeps between which the machine has nothing to do.  */
static void sleeping(void)
{
  for (int i = 0; i < 250; i++)
    msleep(10);
}

/* Five seconds of the HPET with a processor which is never idle.  */
static void busy(void)
{
  uint32_t start = hpet[HPET_COUNTER];
  uint32_t counts = 5 * (1000000000u / (period / 1000000));

  while (hpet[HPET_COUNTER] - start < counts)
    ;
}

/* How long WORK took since boot, in per cent of what the HPET counted.  */
static uint32_t stretch(const char *what, void (*work)(void))
{
  uint32_t since_boot, counted, start;

  printf("%s: begin\n", what);
  since_boot = uptime();
  start = hpet[HPET_COUNTER];
  work();
  counted = (hpet[HPET_COUNTER] - start) / 10000 * (period / 1000) / 100;
  since_boot = uptime() - since_boot;
  printf("%s: %u us since boot in %u us of the HPET\n",
         what, since_boot, counted);
  return since_boot / (counted / 100);
}

int main(int argc, char *argv[], int envc, char *envp[])
{
  const char *why = map_hpet();
  uint32_t idle_percent, busy_percent;

  if (why)
    {
      printf("gnumach-test-skip: %s\n", why);
      return 0;
    }
  idle_percent = stretch("idle", sleeping);
  busy_percent = stretch("busy", busy);
  ASSERT(idle_percent <= 100 + FAST_PERCENT
         && busy_percent <= 100 + FAST_PERCENT, "the clock runs fast");
  return 0;
}
