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
 * thread_info tells the user and the system time of a thread twice, in
 * microseconds and in nanoseconds: both must be the same times.
 */

#include <syscalls.h>
#include <testlib.h>

#include <mach/mach_types.h>
#include <mach/thread_info.h>

#include <mach.user.h>

/* The thread computes until it has this much more user than system time.  */
#define APART_US	50000

static int64_t in_us(int64_t seconds, int64_t microseconds)
{
  return seconds * 1000000 + microseconds;
}

int main(int argc, char *argv[], int envc, char *envp[])
{
  struct thread_basic_info info;
  int64_t user, system, user64, system64;

  do {
    mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
    int err;

    for (volatile int i = 0; i < 1000000; i++)
      ;
    err = thread_info(mach_thread_self(), THREAD_BASIC_INFO,
                      (thread_info_t)&info, &count);
    ASSERT_RET(err, "thread_info");
    ASSERT(count == THREAD_BASIC_INFO_COUNT, "the times are not all there");
    user = in_us(info.user_time.seconds, info.user_time.microseconds);
    system = in_us(info.system_time.seconds, info.system_time.microseconds);
  } while (user < system + APART_US);

  user64 = in_us(info.user_time64.seconds, info.user_time64.nanoseconds / 1000);
  system64 = in_us(info.system_time64.seconds,
                   info.system_time64.nanoseconds / 1000);
  printf("thread times: user %d us and %d us, system %d us and %d us\n",
         (int)user, (int)user64, (int)system, (int)system64);
  ASSERT(user64 == user, "user_time64 is not the user time");
  ASSERT(system64 == system, "system_time64 is not the system time");
  return 0;
}
