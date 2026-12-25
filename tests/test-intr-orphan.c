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
 * A userland driver can die while its device still asserts a level-triggered
 * interrupt line, or its device can interrupt once it has died.  The kernel
 * must not be left with that line open and nobody to take it: the processor
 * would be interrupted for ever, and this test would not go on.  A driver
 * which comes back must get the interrupts again, and one which shares the
 * line must keep getting them.
 *
 * QEMU's e1000e is the device: writing its ICS register raises its line and
 * writing the cause back to ICR lowers it again.  Its registers are reached
 * through its I/O port window (the e1000's does nothing in QEMU).  The dead
 * drivers of this test are ports destroyed by it.
 */

#include <testlib.h>
#include <syscalls.h>
#include <device/device_types.h>
#include <device/notify.h>
#include <mach.user.h>
#include <mach_port.user.h>
#include <device.user.h>
#include <mach_i386.user.h>

#define PCI_ADDRESS	0xcf8
#define PCI_DATA	0xcfc
#define E1000E_ID	0x10d38086	/* device 0x10d3 of vendor 0x8086 */

#define ICR		0x00c0
#define ICS		0x00c8
#define IMS		0x00d0
#define IMC		0x00d8
#define CAUSE		0x1

/* A dead driver's unacknowledged interrupt is dropped after 5 s.  */
#define LONG_ENOUGH_MS	8000
#define ARRIVES_MS	5000

static device_t irqdev;
static int irq;
static unsigned short iobase;

static inline void out32(unsigned short port, unsigned int value)
{
  asm volatile ("outl %0, %1" : : "a" (value), "Nd" (port));
}

static inline unsigned int in32(unsigned short port)
{
  unsigned int value;

  asm volatile ("inl %1, %0" : "=a" (value) : "Nd" (port));
  return value;
}

static void allow_ports(unsigned int from, unsigned int to)
{
  mach_port_t perm;
  int err;

  err = i386_io_perm_create(device_priv(), from, to, &perm);
  ASSERT_RET(err, "i386_io_perm_create");
  err = i386_io_perm_modify(mach_task_self(), perm, TRUE);
  ASSERT_RET(err, "i386_io_perm_modify");
}

static unsigned int pci_read(int slot, int reg)
{
  out32(PCI_ADDRESS, 0x80000000 | (slot << 11) | reg);
  return in32(PCI_DATA);
}

static void pci_write(int slot, int reg, unsigned int value)
{
  out32(PCI_ADDRESS, 0x80000000 | (slot << 11) | reg);
  out32(PCI_DATA, value);
}

static void nic_write(unsigned int reg, unsigned int value)
{
  out32(iobase, reg);
  out32(iobase + 4, value);
}

/* Take the cause away again, which lowers the line.  */
static void quiet(void)
{
  nic_write(ICR, ~0U);
}

static void find_nic(void)
{
  int slot;

  allow_ports(PCI_ADDRESS, PCI_DATA + 3);
  for (slot = 0; slot < 32; slot++)
    if (pci_read(slot, 0) == E1000E_ID)
      break;
  ASSERT(slot < 32, "no e1000e: QEMU needs -device e1000e");

  ASSERT(pci_read(slot, 0x18) & 1, "BAR2 is no I/O window");
  iobase = pci_read(slot, 0x18) & ~3;
  irq = pci_read(slot, 0x3c) & 0xff;
  allow_ports(iobase, iobase + 7);
  /* Turn on I/O decoding and let the line be raised (bit 10 clear); the
     status bits in the upper half stay.  */
  pci_write(slot, 0x04, (pci_read(slot, 0x04) & 0xfbff) | 1);

  nic_write(IMC, ~0U);
  quiet();
  nic_write(IMS, CAUSE);
  printf("e1000e in slot %d, ports 0x%x, interrupt line %d\n",
         slot, iobase, irq);
}

static mach_port_t new_driver(void)
{
  mach_port_t port;
  int err;

  err = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port);
  ASSERT_RET(err, "mach_port_allocate");
  err = device_intr_register(irqdev, irq, 0, port, MACH_MSG_TYPE_MAKE_SEND);
  ASSERT_RET(err, "device_intr_register");
  return port;
}

static void die(mach_port_t port)
{
  int err = mach_port_destroy(mach_task_self(), port);

  ASSERT_RET(err, "mach_port_destroy");
}

static void expect_interrupt_within(mach_port_t port, int ms, const char *why)
{
  union
  {
    device_intr_notification_t n;
    char space[128];
  } msg;
  mach_msg_return_t mr;

  mr = mach_msg(&msg.n.intr_header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
                sizeof(msg), port, ms, MACH_PORT_NULL);
  ASSERT(mr != MACH_RCV_TIMED_OUT, why);
  ASSERT_RET(mr, "mach_msg");
  ASSERT(msg.n.intr_header.msgh_id == DEVICE_INTR_NOTIFY && msg.n.id == irq,
         "not the notification of this line");
}

static void expect_interrupt(mach_port_t port, const char *why)
{
  expect_interrupt_within(port, ARRIVES_MS, why);
}

static void acknowledge(mach_port_t port)
{
  int err;

  err = device_intr_ack(irqdev, port, MACH_MSG_TYPE_MAKE_SEND);
  ASSERT_RET(err, "device_intr_ack");
}

/* One interrupt, taken and finished by each of the drivers.  */
static void round_trip(mach_port_t one, mach_port_t other, const char *why)
{
  nic_write(ICS, CAUSE);
  expect_interrupt(one, why);
  if (other != MACH_PORT_NULL)
    expect_interrupt(other, why);
  quiet();
  acknowledge(one);
  if (other != MACH_PORT_NULL)
    acknowledge(other);
}

int main(int argc, char *argv[], int envc, char *envp[])
{
  mach_port_t a, b, c, d, e;
  int err, i;

  find_nic();
  err = device_open(device_priv(), D_READ | D_WRITE, "irq", &irqdev);
  ASSERT_RET(err, "device_open irq");

  a = new_driver();
  round_trip(a, MACH_PORT_NULL, "no interrupt to begin with");

  /* A second driver of the line dies: the first one keeps its interrupts.  */
  b = new_driver();
  round_trip(a, b, "not both drivers of the line were told");
  die(b);
  round_trip(a, MACH_PORT_NULL, "the other driver's death shut the line");
  msleep(500);
  round_trip(a, MACH_PORT_NULL, "the other driver's death shut the line");
  printf("one of two drivers died, the other one is served\n");

  /* The same with the line left asserted by the one which dies: the line has
     a driver still, which hears of it again and again.  */
  b = new_driver();
  nic_write(ICS, CAUSE);
  expect_interrupt(a, "not both drivers of the line were told");
  expect_interrupt(b, "not both drivers of the line were told");
  die(b);
  for (i = 0; i < 20; i++)
    {
      acknowledge(a);
      expect_interrupt_within(a, LONG_ENOUGH_MS,
                              "the other driver's death shut the line");
    }
  quiet();
  acknowledge(a);
  printf("one of two drivers died with the line asserted, "
         "the other one is served\n");

  /* The driver dies with its interrupt outstanding and the line asserted.  */
  nic_write(ICS, CAUSE);
  expect_interrupt(a, "no interrupt before the death");
  die(a);
  msleep(LONG_ENOUGH_MS);
  printf("the driver died with the line asserted, the system goes on\n");

  /* The line is still asserted: the next driver hears of it at once.  */
  c = new_driver();
  expect_interrupt(c, "the line stayed shut for the next driver");
  quiet();
  acknowledge(c);
  round_trip(c, MACH_PORT_NULL, "no second interrupt for the next driver");
  printf("the next driver is served\n");

  /* Two drivers die with nothing outstanding; then the device interrupts.  */
  d = new_driver();
  round_trip(c, d, "not both drivers of the line were told");
  die(c);
  die(d);
  nic_write(ICS, CAUSE);
  msleep(LONG_ENOUGH_MS);
  printf("the device interrupted after its drivers died, the system goes on\n");

  e = new_driver();
  expect_interrupt(e, "the line stayed shut after two drivers died");
  quiet();
  acknowledge(e);
  round_trip(e, MACH_PORT_NULL, "no second interrupt after two drivers died");
  printf("and the next driver is served again\n");

  die(e);
  nic_write(IMC, ~0U);
  return 0;
}
