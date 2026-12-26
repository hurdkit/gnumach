/*
 * A timed wait ends at its time on the processors which do not keep the
 * clock, too.  The one which does, the first, may be asleep with its tick
 * stopped (--enable-tickless): it has to be told of a wait which ends
 * before it would wake by itself, and the time which it has slept must not
 * be taken off a wait which begins meanwhile.
 *
 * The default processor set holds the first processor alone, so a thread
 * which is assigned to the other set leaves that one with nothing to do.
 * Where there is one processor, only that one is measured.
 */

#include <syscalls.h>
#include <testlib.h>

#include <mach/mach_types.h>
#include <mach/processor_info.h>

#include <gnumach.user.h>
#include <mach.user.h>
#include <mach_host.user.h>

#define GSYNC_TIMED 0x04

/* A wait ends at a tick of 10 ms, the one after its time or the next, and a
   busy host of a virtual machine adds to that; one which is not told of
   sleeps 55 ms.  */
#define LATE_US 25000
/* A short wait begun after the first processor has slept: the tick after its
   time, or the next.  */
#define AFTER_WORK_LATE_US 20000
#define SHORT_MS 10
#define SHORT_WAITS 50
#define LONG_MS 100
#define LONG_WAITS 10
/* Longer than the first processor sleeps at most.  */
#define SPIN_US 30000

static unsigned long long uptime(void)
{
  time_value64_t t;
  int err = host_get_uptime64(mach_host_self(), &t);

  ASSERT_RET(err, "host_get_uptime64");
  return (unsigned long long)t.seconds * 1000000 + t.nanoseconds / 1000;
}

static void wait_msg(mach_port_t port, unsigned int ms)
{
  mach_msg_header_t msg;
  int err = mach_msg(&msg, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof msg,
                     port, ms, MACH_PORT_NULL);

  ASSERT(err == MACH_RCV_TIMED_OUT, "the wait for a message did not time out");
}

static void wait_gsync(mach_port_t port, unsigned int ms)
{
  static uint32_t word;
  int err = gsync_wait(mach_task_self(), (vm_offset_t)&word, 0, 0, ms,
                       GSYNC_TIMED);

  (void)port;
  ASSERT(err == KERN_TIMEDOUT, "gsync_wait did not time out");
}

/* The number of waits which were early or late, of both kinds.  */
static int measure(const char *where, const char *what,
                   void (*wait)(mach_port_t, unsigned int), mach_port_t port)
{
  unsigned int early = 0, late_short = 0, late_long = 0, late_after = 0;
  unsigned long long start, took, most_early = 0, most_late = 0;

  for (int i = 0; i < SHORT_WAITS; i++)
    {
      start = uptime();
      wait(port, SHORT_MS);
      took = uptime() - start;
      if (took < SHORT_MS * 1000)
        {
          early++;
          if (SHORT_MS * 1000 - took > most_early)
            most_early = SHORT_MS * 1000 - took;
        }
      else if (took > SHORT_MS * 1000 + LATE_US)
        late_short++;
      if (took > SHORT_MS * 1000 && took - SHORT_MS * 1000 > most_late)
        most_late = took - SHORT_MS * 1000;
    }
  /* Each begins after this thread has had its processor for a while, in
     which the first one had nothing to do.  */
  for (int i = 0; i < LONG_WAITS; i++)
    {
      start = uptime();
      while (uptime() - start < SPIN_US)
        ;
      start = uptime();
      wait(port, LONG_MS);
      took = uptime() - start;
      if (took < LONG_MS * 1000)
        {
          early++;
          if (LONG_MS * 1000 - took > most_early)
            most_early = LONG_MS * 1000 - took;
        }
      else if (took > LONG_MS * 1000 + LATE_US)
        late_long++;
    }

  /* A short wait which begins then ends as soon as any other.  */
  for (int i = 0; i < LONG_WAITS; i++)
    {
      start = uptime();
      while (uptime() - start < SPIN_US)
        ;
      start = uptime();
      wait(port, SHORT_MS);
      took = uptime() - start;
      if (took < SHORT_MS * 1000)
        early++;
      else if (took > SHORT_MS * 1000 + AFTER_WORK_LATE_US)
        late_after++;
    }

  printf("%s, %s: %u waits early, by up to %u us; %u of %u short and %u of %u "
         "long ones more than %u us late, short ones by up to %u us; %u of %u "
         "short ones after work more than %u us late\n",
         where, what, early, (unsigned)most_early, late_short, SHORT_WAITS,
         late_long, LONG_WAITS, LATE_US, (unsigned)most_late, late_after,
         LONG_WAITS, AFTER_WORK_LATE_US);
  /* Single late waits come from the host.  */
  return early > 0 || late_short > SHORT_WAITS / 10
         || late_long > LONG_WAITS / 5 || late_after > LONG_WAITS / 5;
}

static int run(const char *where)
{
  mach_port_t port = mach_reply_port();
  int bad = measure(where, "mach_msg", wait_msg, port);

  bad |= measure(where, "gsync_wait", wait_gsync, port);
  return bad;
}

/* The processor set which is not this task's, if there is one.  */
static mach_port_t other_set(void)
{
  mach_port_t assigned = MACH_PORT_NULL, set = MACH_PORT_NULL;
  processor_set_name_array_t psets = 0;
  mach_msg_type_number_t npsets = 0;
  int err;

  err = task_get_assignment(mach_task_self(), &assigned);
  ASSERT_RET(err, "task_get_assignment");
  err = host_processor_sets(mach_host_self(), &psets, &npsets);
  ASSERT_RET(err, "host_processor_sets");

  for (mach_msg_type_number_t i = 0; i < npsets; i++)
    if (psets[i] != assigned)
      {
        err = host_processor_set_priv(host_priv(), psets[i], &set);
        ASSERT_RET(err, "host_processor_set_priv");
      }
  return set;
}

int main(int argc, char *argv[], int envc, char *envp[])
{
  mach_port_t set = other_set();
  int bad = run("first processor");

  if (set != MACH_PORT_NULL)
    {
      int err = thread_assign(mach_thread_self(), set);

      ASSERT_RET(err, "thread_assign");
      bad |= run("another processor");
    }
  else
    printf("one processor set, nothing else to measure\n");

  ASSERT(!bad, "timed waits did not end at their time");
  return 0;
}
