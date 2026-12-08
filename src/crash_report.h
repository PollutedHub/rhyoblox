// Native crash reporter.  A wasm trap prints `[trap]` from the runtime, but a
// crash in host C code (curl, Dawn, SDL, the host itself) used to end the
// process with no output at all: the log simply stopped.  This reporter names
// the exception, the faulting module+offset and a short stack, writes a
// minidump next to the log, and then lets the crash continue exactly as before.
#ifndef WEBLOX_CRASH_REPORT_H
#define WEBLOX_CRASH_REPORT_H

#include <stdint.h>

// Install after wasm_rt_init() and after allocate_memory(): the handler must
// sit in front of the WABT runtime's own vectored handler, and it needs the
// guest memory range so wasm out-of-bounds faults are left to the runtime.
// `guest_span` should cover the guard region too (8 GiB for wasm32).
void weblox_crash_report_install(const void* guest_base, uint64_t guest_span);

#endif
