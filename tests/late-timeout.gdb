# Hold open the window between softclock taking an expired thread timer off
# the wheel and thread_timeout ending the wait, let the other processor wake
# the waiter and put it to sleep again, then let softclock go on.
#
#   make debug-late-timeout                              (one terminal)
#   gdb -batch -x SRCDIR/tests/late-timeout.gdb gnumach  (another)
#
# both in the build directory.
#
# The kernel must be built with --enable-ncpus=2.

set pagination off
set confirm off
add-symbol-file tests/module-late-timeout
target remote :1234

hbreak thread_timeout if $_streq(((struct thread *)_thread)->name, "waiter")
continue
set $waiter = (struct thread *)_thread
echo processor 0 is held in softclock, before thread_timeout\n
delete

# Only the second processor runs until the sender says that the waiter waits
# again.
set scheduler-locking on
thread 2
set var late_go = 1
break thread.c:thread_set_name if $_streq(name, "proceed")
continue
printf "the waiter waits again: state 0x%x, timer.set 0x%x\n", $waiter->state, $waiter->timer.set
delete

set scheduler-locking off
continue
