// See crash_report.h.  Windows only for now; elsewhere install is a no-op
// (the POSIX WABT runtime already owns SIGSEGV/SIGBUS).
#include "crash_report.h"

#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <dbghelp.h>
#include <io.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define STATUS_HEAP_CORRUPTION_CODE 0xC0000374u
#define STATUS_STACK_BUFFER_OVERRUN_CODE 0xC0000409u
#define CRASH_MAX_REPORTS 8
#define CRASH_MAX_FRAMES 32

typedef BOOL(WINAPI* minidump_write_fn)(HANDLE, DWORD, HANDLE, MINIDUMP_TYPE,
                                        PMINIDUMP_EXCEPTION_INFORMATION,
                                        PMINIDUMP_USER_STREAM_INFORMATION,
                                        PMINIDUMP_CALLBACK_INFORMATION);
typedef BOOL(WINAPI* sym_init_fn)(HANDLE, PCSTR, BOOL);
typedef BOOL(WINAPI* sym_from_addr_fn)(HANDLE, DWORD64, PDWORD64, PSYMBOL_INFO);
typedef DWORD(WINAPI* sym_set_options_fn)(DWORD);

static uintptr_t g_guest_lo, g_guest_hi;
static HANDLE g_err = INVALID_HANDLE_VALUE;  // stderr's OS handle (after freopen)
static char g_dir[MAX_PATH];                 // where crash files go
static volatile LONG g_reports;
static volatile LONG g_dumped;
static CRITICAL_SECTION g_lock;
static HMODULE g_dbghelp;
static minidump_write_fn g_minidump;
static sym_from_addr_fn g_sym_from_addr;
static int g_sym_ready;

// Report output goes straight to the OS handle (no CRT stream lock: the crash
// may have happened inside fprintf or malloc) and to crash-<time>.txt.
static HANDLE g_txt = INVALID_HANDLE_VALUE;

static void out(const char* fmt, ...) {
  char buf[1024];
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(buf, sizeof buf, fmt, ap);
  va_end(ap);
  if (n < 0) return;
  if (n >= (int)sizeof buf) n = (int)sizeof buf - 1;
  DWORD w;
  if (g_err != INVALID_HANDLE_VALUE) WriteFile(g_err, buf, (DWORD)n, &w, NULL);
  if (g_txt != INVALID_HANDLE_VALUE) WriteFile(g_txt, buf, (DWORD)n, &w, NULL);
}

static const char* code_name(DWORD code) {
  switch (code) {
    case EXCEPTION_ACCESS_VIOLATION: return "ACCESS_VIOLATION";
    case EXCEPTION_IN_PAGE_ERROR: return "IN_PAGE_ERROR";
    case EXCEPTION_ILLEGAL_INSTRUCTION: return "ILLEGAL_INSTRUCTION";
    case EXCEPTION_PRIV_INSTRUCTION: return "PRIV_INSTRUCTION";
    case EXCEPTION_INT_DIVIDE_BY_ZERO: return "INT_DIVIDE_BY_ZERO";
    case EXCEPTION_ARRAY_BOUNDS_EXCEEDED: return "ARRAY_BOUNDS_EXCEEDED";
    case EXCEPTION_DATATYPE_MISALIGNMENT: return "DATATYPE_MISALIGNMENT";
    case EXCEPTION_STACK_OVERFLOW: return "STACK_OVERFLOW";
    case STATUS_HEAP_CORRUPTION_CODE: return "HEAP_CORRUPTION";
    case STATUS_STACK_BUFFER_OVERRUN_CODE: return "STACK_BUFFER_OVERRUN";
    default: return NULL;
  }
}

/* "rbx-http-fetch-3" etc.: SDL names each worker thread (src/thread.c). */
static void thread_name(char* out, size_t cap) {
  out[0] = 0;
  typedef HRESULT(WINAPI * get_desc_fn)(HANDLE, PWSTR*);
  static get_desc_fn get_desc;
  static int looked;
  if (!looked) {
    looked = 1;
    HMODULE k32 = GetModuleHandleA("kernel32.dll");
    if (k32) get_desc = (get_desc_fn)(void*)GetProcAddress(k32, "GetThreadDescription");
  }
  if (!get_desc) return;
  PWSTR wide = NULL;
  if (SUCCEEDED(get_desc(GetCurrentThread(), &wide)) && wide) {
    WideCharToMultiByte(CP_UTF8, 0, wide, -1, out, (int)cap, NULL, NULL);
    LocalFree(wide);
  }
}

static int in_guest(uintptr_t a) {
  return g_guest_hi && a >= g_guest_lo && a < g_guest_hi;
}

static void open_files(char* stamp, size_t cap) {
  SYSTEMTIME t;
  GetLocalTime(&t);
  static volatile LONG seq;
  snprintf(stamp, cap, "%04u%02u%02u-%02u%02u%02u-%ld", t.wYear, t.wMonth,
           t.wDay, t.wHour, t.wMinute, t.wSecond, (long)InterlockedIncrement(&seq));
  if (!g_dir[0]) return;
  char path[MAX_PATH + 64];
  snprintf(path, sizeof path, "%s\\crash-%s.txt", g_dir, stamp);
  g_txt = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ, NULL,
                      CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
}

static void print_addr(const char* label, DWORD64 addr) {
  HMODULE mod = NULL;
  char name[MAX_PATH] = "?";
  if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                             GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                         (LPCSTR)(uintptr_t)addr, &mod) &&
      mod) {
    char full[MAX_PATH];
    DWORD n = GetModuleFileNameA(mod, full, sizeof full);
    if (n) {
      const char* base = strrchr(full, '\\');
      snprintf(name, sizeof name, "%s", base ? base + 1 : full);
    }
  }
  char sym[160] = "";
  if (g_sym_ready && g_sym_from_addr) {
    union {
      SYMBOL_INFO info;
      char raw[sizeof(SYMBOL_INFO) + 256];
    } s;
    memset(&s, 0, sizeof s);
    s.info.SizeOfStruct = sizeof(SYMBOL_INFO);
    s.info.MaxNameLen = 255;
    DWORD64 disp = 0;
    if (g_sym_from_addr(GetCurrentProcess(), addr, &disp, &s.info))
      snprintf(sym, sizeof sym, " %s+0x%llx", s.info.Name,
               (unsigned long long)disp);
  }
  if (mod)
    out("[crash]   %s %s+0x%llx%s\n", label, name,
        (unsigned long long)(addr - (DWORD64)(uintptr_t)mod), sym);
  else
    out("[crash]   %s 0x%llx (no module)\n", label, (unsigned long long)addr);
}

static void print_stack(const CONTEXT* ctx_in) {
#if defined(_M_X64) || defined(__x86_64__)
  CONTEXT ctx = *ctx_in;
  for (int i = 0; i < CRASH_MAX_FRAMES && ctx.Rip; ++i) {
    char label[16];
    snprintf(label, sizeof label, "#%02d", i);
    print_addr(label, ctx.Rip);
    // Stop rather than fault inside the reporter if the stack is garbage.
    MEMORY_BASIC_INFORMATION mbi;
    if (!ctx.Rsp ||
        !VirtualQuery((void*)(uintptr_t)ctx.Rsp, &mbi, sizeof mbi) ||
        mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)))
      break;
    DWORD64 image_base = 0;
    PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(ctx.Rip, &image_base, NULL);
    if (!fn) {
      // Leaf function: return address is at [rsp].
      ctx.Rip = *(DWORD64*)(uintptr_t)ctx.Rsp;
      ctx.Rsp += 8;
      continue;
    }
    void* handler_data = NULL;
    DWORD64 frame = 0;
    RtlVirtualUnwind(UNW_FLAG_NHANDLER, image_base, ctx.Rip, fn, &ctx,
                     &handler_data, &frame, NULL);
  }
#else
  print_addr("pc", (DWORD64)(uintptr_t)ctx_in);
#endif
}

static void write_dump(EXCEPTION_POINTERS* info, const char* stamp) {
  if (!g_minidump || !g_dir[0]) return;
  if (InterlockedIncrement(&g_dumped) > 2) return;  // first-chance + unhandled
  char path[MAX_PATH + 64];
  snprintf(path, sizeof path, "%s\\crash-%s.dmp", g_dir, stamp);
  HANDLE f = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                         FILE_ATTRIBUTE_NORMAL, NULL);
  if (f == INVALID_HANDLE_VALUE) return;
  MINIDUMP_EXCEPTION_INFORMATION mei;
  mei.ThreadId = GetCurrentThreadId();
  mei.ExceptionPointers = info;
  mei.ClientPointers = FALSE;
  MINIDUMP_TYPE type =
      (MINIDUMP_TYPE)(MiniDumpNormal | MiniDumpWithThreadInfo |
                      MiniDumpWithUnloadedModules |
                      MiniDumpWithIndirectlyReferencedMemory);
  BOOL ok = g_minidump(GetCurrentProcess(), GetCurrentProcessId(), f, type,
                       info ? &mei : NULL, NULL, NULL);
  CloseHandle(f);
  out("[crash] minidump %s %s\n", ok ? "written to" : "FAILED for", path);
}

/* GPU drivers (and a few system DLLs) raise and catch their own access
 * violations, so a first-chance fault in another module is only noted in
 * text.  A fault inside rhyoblox.exe (host code plus the statically linked
 * curl, SDL, ngtcp2, engine) or an unhandled one gets the one minidump. */
static int in_main_exe(const void* addr) {
  HMODULE mod = NULL;
  if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                              GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                          (LPCSTR)addr, &mod))
    return 0;
  return mod == GetModuleHandleA(NULL);
}

static void report(EXCEPTION_POINTERS* info, const char* why) {
  if (InterlockedIncrement(&g_reports) > CRASH_MAX_REPORTS) return;
  EnterCriticalSection(&g_lock);
  char stamp[32];
  open_files(stamp, sizeof stamp);
  const EXCEPTION_RECORD* rec = info->ExceptionRecord;
  const char* name = code_name(rec->ExceptionCode);
  out("\n[crash] ===== native crash (%s) =====\n", why);
  char tname[96];
  thread_name(tname, sizeof tname);
  out("[crash] code=0x%08lX %s thread=%lu (%s)\n",
      (unsigned long)rec->ExceptionCode, name ? name : "",
      (unsigned long)GetCurrentThreadId(), tname[0] ? tname : "main or unnamed");
  if ((rec->ExceptionCode == EXCEPTION_ACCESS_VIOLATION ||
       rec->ExceptionCode == EXCEPTION_IN_PAGE_ERROR) &&
      rec->NumberParameters >= 2) {
    const ULONG_PTR kind = rec->ExceptionInformation[0];
    out("[crash] %s address 0x%llx\n",
        kind == 0 ? "read of" : kind == 1 ? "write to" : "execute at",
        (unsigned long long)rec->ExceptionInformation[1]);
  }
  print_addr("at", (DWORD64)(uintptr_t)rec->ExceptionAddress);
  out("[crash] stack:\n");
  print_stack(info->ContextRecord);
  if (!strcmp(why, "unhandled") || in_main_exe(rec->ExceptionAddress))
    write_dump(info, stamp);
  else
    out("[crash] (fault is in another module; no dump unless it goes unhandled)\n");
  out("[crash] ===== send this block, the .txt and the .dmp =====\n\n");
  if (g_txt != INVALID_HANDLE_VALUE) {
    CloseHandle(g_txt);
    g_txt = INVALID_HANDLE_VALUE;
  }
  LeaveCriticalSection(&g_lock);
}

// Registered CALL_FIRST after the WABT runtime's handler, so it runs before
// it.  It never handles anything: it only reports, then lets the existing
// chain (WABT's OOB/exhaustion trap, then the OS) do what it always did.
static LONG WINAPI crash_veh(EXCEPTION_POINTERS* info) {
  const EXCEPTION_RECORD* rec = info->ExceptionRecord;
  const DWORD code = rec->ExceptionCode;
  if (code == EXCEPTION_STACK_OVERFLOW) {
    // Almost no stack left here: no formatting, no dump.  Guest recursion
    // overflows are turned into a wasm trap by the runtime right after this.
    static const char msg[] =
        "\n[crash] STACK_OVERFLOW (the runtime may turn this into a trap)\n";
    DWORD w;
    if (g_err != INVALID_HANDLE_VALUE)
      WriteFile(g_err, msg, sizeof msg - 1, &w, NULL);
    return EXCEPTION_CONTINUE_SEARCH;
  }
  if (!code_name(code)) return EXCEPTION_CONTINUE_SEARCH;
  if ((code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_IN_PAGE_ERROR) &&
      rec->NumberParameters >= 2 && in_guest(rec->ExceptionInformation[1]))
    return EXCEPTION_CONTINUE_SEARCH;  // wasm out-of-bounds: a normal trap
  report(info, "first-chance");
  return EXCEPTION_CONTINUE_SEARCH;
}

static LONG WINAPI crash_unhandled(EXCEPTION_POINTERS* info) {
  report(info, "unhandled");
  return EXCEPTION_CONTINUE_SEARCH;
}

static void crash_abort(int sig) {
  (void)sig;
  static const char msg[] = "\n[crash] abort() called (SIGABRT)\n";
  DWORD w;
  if (g_err != INVALID_HANDLE_VALUE)
    WriteFile(g_err, msg, sizeof msg - 1, &w, NULL);
  if (g_dir[0]) {
    char stamp[32];
    open_files(stamp, sizeof stamp);
    if (g_txt != INVALID_HANDLE_VALUE) {
      WriteFile(g_txt, msg, sizeof msg - 1, &w, NULL);
      CloseHandle(g_txt);
      g_txt = INVALID_HANDLE_VALUE;
    }
  }
  signal(SIGABRT, SIG_DFL);
  abort();
}

static void pick_dir(void) {
  const char* log = getenv("WEBLOX_LOG_FILE");
  if (log && *log) {
    snprintf(g_dir, sizeof g_dir, "%s", log);
    char* slash = strrchr(g_dir, '\\');
    char* fwd = strrchr(g_dir, '/');
    if (fwd > slash) slash = fwd;
    if (slash) {
      *slash = 0;
      return;
    }
  }
  const char* home = getenv("USERPROFILE");
  if (home && *home) {
    snprintf(g_dir, sizeof g_dir, "%s\\rhyoblox", home);
    CreateDirectoryA(g_dir, NULL);
    return;
  }
  GetTempPathA(sizeof g_dir, g_dir);
  size_t n = strlen(g_dir);
  if (n && (g_dir[n - 1] == '\\' || g_dir[n - 1] == '/')) g_dir[n - 1] = 0;
}

void weblox_crash_report_install(const void* guest_base, uint64_t guest_span) {
  static int installed;
  if (installed) return;
  installed = 1;
  if (getenv("WEBLOX_NO_CRASH_REPORT")) return;
  InitializeCriticalSection(&g_lock);
  g_guest_lo = (uintptr_t)guest_base;
  g_guest_hi = guest_base ? g_guest_lo + (uintptr_t)guest_span : 0;
  intptr_t h = _get_osfhandle(_fileno(stderr));
  g_err = (h == -1 || h == -2) ? GetStdHandle(STD_ERROR_HANDLE) : (HANDLE)h;
  pick_dir();

  g_dbghelp = LoadLibraryA("dbghelp.dll");
  if (g_dbghelp) {
    g_minidump =
        (minidump_write_fn)(void*)GetProcAddress(g_dbghelp, "MiniDumpWriteDump");
    sym_set_options_fn set_opts =
        (sym_set_options_fn)(void*)GetProcAddress(g_dbghelp, "SymSetOptions");
    sym_init_fn init = (sym_init_fn)(void*)GetProcAddress(g_dbghelp, "SymInitialize");
    g_sym_from_addr =
        (sym_from_addr_fn)(void*)GetProcAddress(g_dbghelp, "SymFromAddr");
    if (set_opts) set_opts(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_FAIL_CRITICAL_ERRORS);
    // Symbols come from a .pdb beside the exe when one ships; without it the
    // module+offset lines still identify the function against a build map.
    if (init && g_sym_from_addr)
      g_sym_ready = init(GetCurrentProcess(), NULL, TRUE) ? 1 : 0;
  }

  AddVectoredExceptionHandler(1 /* CALL_FIRST */, crash_veh);
  SetUnhandledExceptionFilter(crash_unhandled);
  signal(SIGABRT, crash_abort);
  fprintf(stderr, "[crash] reporter armed (files go to %s)\n", g_dir);
}

#else  // !_WIN32

void weblox_crash_report_install(const void* guest_base, uint64_t guest_span) {
  (void)guest_base;
  (void)guest_span;
}

#endif
