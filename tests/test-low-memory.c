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

/* Booted with less memory than the other tests.  When the other processors
   start, the kernel has already used some of its memory.  What they start
   with, code and page tables, must not lie in memory which was given to
   someone else.  Otherwise the kernel stops before this program runs.  */

#include <syscalls.h>
#include <testlib.h>

#include <mach/host_info.h>
#include <mach/mach_types.h>

#include <mach_host.user.h>

int
main (int argc, char *argv[], int envc, char *envp[])
{
  struct host_basic_info info;
  mach_msg_type_number_t count = HOST_BASIC_INFO_COUNT;

  ASSERT_RET (host_info (mach_host_self (), HOST_BASIC_INFO,
                         (host_info_t) &info, &count), "host_info");
  printf ("%d processors, %u MiB of memory\n", info.avail_cpus,
          (unsigned int) (info.memory_size >> 20));
  return 0;
}
