#include "ExceptionHandler.h"
#include "StackWatcher.h"
#include "CrashReport_info.h"
#include <fstream>
#include <sstream>
#include <signal.h>
#include <new>
#include <malloc.h>   // for _resetstkoflw
#include <windows.h>
#include <DbgHelp.h>
#include <heapapi.h>  // for HeapSetInformation
#include <psapi.h>    // for GetProcessMemoryInfo
#include <tlhelp32.h> // for CreateToolhelp32Snapshot, Thread32First/Next
#include <iomanip> // for std::put_time
#include <ctime>
#include <chrono>

#pragma comment(lib, "Psapi.lib")


// Define the maximum stack frames to capture
#define MAX_FRAMES 100

namespace CrashReport
{
	static LONG WINAPI ExceptionHandlerCallback(EXCEPTION_POINTERS* pExceptionPointers);
	static int s_abortSignal = 0;
	volatile long ExceptionHandler::s_crashFlag = 0;
	volatile long ExceptionHandler::s_crashOwnerTid = 0;
	EXCEPTION_POINTERS* ExceptionHandler::s_lastExceptionPointers = nullptr;
	int ExceptionHandler::s_exitCode = 1;
	bool ExceptionHandler::s_timestampedNames = false;

	// Custom exception code for signal-based crashes (so SEH filter can catch them)
	#define CRASH_REPORT_SIGNAL_EXCEPTION 0xE0000001

	// Helper that raises a benign SEH exception so the SEH path captures
	// EXCEPTION_POINTERS for a minidump. Used by onTerminate when we don't
	// already have exception pointers (signal/terminate path).
	// The dump itself is written later, after the text report (see onTerminate).
	static int captureCurrentContextFilter(EXCEPTION_POINTERS* p);
	static void captureCurrentContext()
	{
		__try {
			RaiseException(CRASH_REPORT_SIGNAL_EXCEPTION, 0, 0, nullptr);
		}
		__except (captureCurrentContextFilter(GetExceptionInformation())) {
			// context copied in filter
		}
	}

	// Ends the process without running static destructors / atexit handlers,
	// which could hang or crash after the report was written.
	[[noreturn]] static void exitCrashedProcess()
	{
		TerminateProcess(GetCurrentProcess(), static_cast<UINT>(ExceptionHandler::getExitCode()));
		for (;;) Sleep(INFINITE);
	}

	// Thread that faulted (differs from the owner when a stack-overflow worker reports).
	static DWORD s_crashThreadId = 0;

	// True while the user's exception callback runs (on the crash-owning thread).
	static volatile bool s_inCallback = false;

	// Losing threads (and the stack-overflow wait) park this long. The winner ends
	// the process when done, so this is only a generous safety net for a wedged winner.
	static const DWORD kLoserWaitMs = 120000;

	[[noreturn]] static void waitForWinnerThenExit()
	{
		Sleep(kLoserWaitMs);
		exitCrashedProcess();
	}

	// Exe path for the dump-helper relaunch, captured in setup().
	static wchar_t s_exePathW[MAX_PATH] = {};

	// Text passed to ExceptionHandler::report(); empty for real crashes.
	static char s_reportReason[512] = {};

	extern "C" void abortHandle(int signal_number)
	{
		s_abortSignal = signal_number;
		// Re-raise as SEH exception so the unhandled exception filter is called
		// (which captures EXCEPTION_POINTERS for the minidump).
		ULONG_PTR args[1] = { static_cast<ULONG_PTR>(signal_number) };
		RaiseException(CRASH_REPORT_SIGNAL_EXCEPTION, 0, 1, args);
		// If RaiseException returns (it shouldn't for unhandled), fall through to terminate.
		ExceptionHandler::terminate();
	}

	static const char* abortSignalToString(int signal)
	{
		switch (signal)
		{
		case SIGINT: return "SIGINT: interrupt";
		case SIGILL: return "SIGILL: illegal instruction - invalid function image";
		case SIGFPE: return "SIGFPE: floating point exception";
		case SIGSEGV: return "SIGSEGV: segment violation";
		case SIGTERM: return "SIGTERM: Software termination signal from kill";
		case SIGBREAK: return "SIGBREAK: Ctrl-Break sequence";
		case SIGABRT: return "SIGABRT: abnormal termination triggered by abort call";
		case SIGABRT_COMPAT: return "SIGABRT_COMPAT: SIGABRT compatible with other platforms, same as SIGABRT";
		}
		return "Unknown signal";
	}

	static std::string getCurrentDateTime()
	{
		// Get current time
		auto now = std::chrono::system_clock::now();
		std::time_t currentTime = std::chrono::system_clock::to_time_t(now);

		// Convert current time to local time
		std::tm localTime;
		localtime_s(&localTime, &currentTime);

		// Format the time as a string
		std::ostringstream oss;
		oss << std::put_time(&localTime, "%Y-%m-%d %H:%M:%S");

		return oss.str();
	}

	// Convert Windows exception code to human-readable string.
	static const char* exceptionCodeToString(DWORD code)
	{
		switch (code)
		{
		case EXCEPTION_ACCESS_VIOLATION:         return "EXCEPTION_ACCESS_VIOLATION (memory access fault)";
		case EXCEPTION_ARRAY_BOUNDS_EXCEEDED:    return "EXCEPTION_ARRAY_BOUNDS_EXCEEDED";
		case EXCEPTION_BREAKPOINT:               return "EXCEPTION_BREAKPOINT";
		case EXCEPTION_DATATYPE_MISALIGNMENT:    return "EXCEPTION_DATATYPE_MISALIGNMENT";
		case EXCEPTION_FLT_DENORMAL_OPERAND:     return "EXCEPTION_FLT_DENORMAL_OPERAND";
		case EXCEPTION_FLT_DIVIDE_BY_ZERO:       return "EXCEPTION_FLT_DIVIDE_BY_ZERO";
		case EXCEPTION_FLT_INEXACT_RESULT:       return "EXCEPTION_FLT_INEXACT_RESULT";
		case EXCEPTION_FLT_INVALID_OPERATION:    return "EXCEPTION_FLT_INVALID_OPERATION";
		case EXCEPTION_FLT_OVERFLOW:             return "EXCEPTION_FLT_OVERFLOW";
		case EXCEPTION_FLT_STACK_CHECK:          return "EXCEPTION_FLT_STACK_CHECK";
		case EXCEPTION_FLT_UNDERFLOW:            return "EXCEPTION_FLT_UNDERFLOW";
		case EXCEPTION_ILLEGAL_INSTRUCTION:      return "EXCEPTION_ILLEGAL_INSTRUCTION";
		case EXCEPTION_IN_PAGE_ERROR:            return "EXCEPTION_IN_PAGE_ERROR (page fault)";
		case EXCEPTION_INT_DIVIDE_BY_ZERO:       return "EXCEPTION_INT_DIVIDE_BY_ZERO";
		case EXCEPTION_INT_OVERFLOW:             return "EXCEPTION_INT_OVERFLOW";
		case EXCEPTION_INVALID_DISPOSITION:      return "EXCEPTION_INVALID_DISPOSITION";
		case EXCEPTION_NONCONTINUABLE_EXCEPTION: return "EXCEPTION_NONCONTINUABLE_EXCEPTION";
		case EXCEPTION_PRIV_INSTRUCTION:         return "EXCEPTION_PRIV_INSTRUCTION";
		case EXCEPTION_SINGLE_STEP:              return "EXCEPTION_SINGLE_STEP";
		case EXCEPTION_STACK_OVERFLOW:           return "EXCEPTION_STACK_OVERFLOW";
		case 0xC0000374:                         return "STATUS_HEAP_CORRUPTION";
		case 0xC0000409:                         return "STATUS_STACK_BUFFER_OVERRUN (/GS check failed)";
		case 0xE06D7363:                         return "EXCEPTION_CXX (unhandled C++ exception)";
		case 0xE0434352:                         return "EXCEPTION_CLR (.NET runtime exception)";
		case 0xE0000001:                         return "CRASH_REPORT_SIGNAL_EXCEPTION (re-raised from signal)";
		default:                                 return "Unknown exception code";
		}
	}

	// Format the access type for an EXCEPTION_ACCESS_VIOLATION.
	static const char* accessTypeToString(ULONG_PTR type)
	{
		switch (type)
		{
		case 0:  return "read";
		case 1:  return "write";
		case 8:  return "DEP (data execution prevention)";
		default: return "unknown";
		}
	}

	// Print exception details (code, address, access info, etc.) to a stream.
	static void writeExceptionInfo(std::ostream& s, EXCEPTION_POINTERS* p)
	{
		s << "------ Exception Information ------\n";
		if (s_reportReason[0])
			s << "  Exception Text:    " << s_reportReason << "\n";
		if (!p || !p->ExceptionRecord)
		{
			if (!s_reportReason[0])
				s << "  No exception record available (terminate-handler path)\n";
			s << "\n";
			return;
		}

		EXCEPTION_RECORD* rec = p->ExceptionRecord;
		s << "  Exception Code:    0x" << std::hex << std::uppercase
		  << rec->ExceptionCode << std::dec << " (" << (rec->ExceptionCode == CRASH_REPORT_SIGNAL_EXCEPTION && s_reportReason[0]
			  ? "CRASH_REPORT_SIGNAL_EXCEPTION (ExceptionHandler::report())"
			  : exceptionCodeToString(rec->ExceptionCode)) << ")\n";
		s << "  Exception Flags:   0x" << std::hex << rec->ExceptionFlags << std::dec
		  << (rec->ExceptionFlags & EXCEPTION_NONCONTINUABLE ? " (non-continuable)" : "") << "\n";
		s << "  Exception Address: 0x" << std::hex << reinterpret_cast<uintptr_t>(rec->ExceptionAddress) << std::dec << "\n";
		s << "  Parameters:        " << rec->NumberParameters << "\n";

		// Decode exception-specific parameters.
		if (rec->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && rec->NumberParameters >= 2)
		{
			ULONG_PTR accessType = rec->ExceptionInformation[0];
			ULONG_PTR accessAddr = rec->ExceptionInformation[1];
			s << "  Access Type:       " << accessTypeToString(accessType) << "\n";
			s << "  Accessed Address:  0x" << std::hex << accessAddr << std::dec;
			if (accessAddr < 0x10000)
				s << " (likely null/invalid pointer)";
			s << "\n";
		}
		else if (rec->ExceptionCode == EXCEPTION_IN_PAGE_ERROR && rec->NumberParameters >= 3)
		{
			s << "  Access Type:       " << accessTypeToString(rec->ExceptionInformation[0]) << "\n";
			s << "  Accessed Address:  0x" << std::hex << rec->ExceptionInformation[1] << std::dec << "\n";
			s << "  NTSTATUS:          0x" << std::hex << rec->ExceptionInformation[2] << std::dec << "\n";
		}
		else if (rec->ExceptionCode == 0xE06D7363 && rec->NumberParameters >= 2)
		{
			// MSVC C++ exception: parameters are [magic, obj_ptr, throw_info, base_addr (x64)]
			s << "  C++ Object Addr:   0x" << std::hex << rec->ExceptionInformation[1] << std::dec << "\n";
			s << "  (See \"C++ Exception\" section below for what() message if available)\n";
		}

		// Chained inner exception (null for almost all crashes).
		if (const EXCEPTION_RECORD* inner = rec->ExceptionRecord)
		{
			s << "  Chained Exception: 0x" << std::hex << std::uppercase << inner->ExceptionCode << std::dec
			  << " (" << exceptionCodeToString(inner->ExceptionCode) << ") at 0x"
			  << std::hex << reinterpret_cast<uintptr_t>(inner->ExceptionAddress) << std::dec << "\n";
		}
		s << "\n";
	}

	// Decode an MSVC C++ exception record (code 0xE06D7363) without rethrowing:
	// ExceptionInformation = [magic, object, ThrowInfo, image base (x64 only)].
	// ThrowInfo/CatchableTypeArray/CatchableType/TypeDescriptor are linked by
	// 32-bit RVAs from the image base on x64 (base = 0 on x86 where they are
	// absolute pointers, so `base + value` works for both).
	// Fills the thrown type name and, when the type derives from std::exception,
	// what(). Any bad pointer is swallowed by __try; returns false on failure.
	// No objects with destructors in here (required for __try).
	static bool decodeCxxException(const EXCEPTION_RECORD* rec, char* typeName, size_t typeCap,
		char* what, size_t whatCap)
	{
		typeName[0] = what[0] = '\0';
		ULONG_PTR base = 0;
	#if defined(_WIN64)
		if (rec->NumberParameters < 4) return false;
		base = rec->ExceptionInformation[3];
	#else
		if (rec->NumberParameters < 3) return false;
	#endif
		struct CatchableType { unsigned props; int pType; int mdisp, pdisp, vdisp; int size; int copyFn; };
		struct CatchableTypeArray { int count; int types[1]; };
		struct ThrowInfoLayout { int attrs; int unwind; int compat; int catchableArray; };
		bool ok = false;
		__try
		{
			const ULONG_PTR obj = rec->ExceptionInformation[1];
			const auto* ti = reinterpret_cast<const ThrowInfoLayout*>(rec->ExceptionInformation[2]);
			const auto* cta = reinterpret_cast<const CatchableTypeArray*>(base + ti->catchableArray);
			for (int i = 0; i < cta->count && i < 32; ++i)
			{
				const auto* ct = reinterpret_cast<const CatchableType*>(base + cta->types[i]);
				// TypeDescriptor: { void* vftable; void* spare; char name[]; }
				const char* name = reinterpret_cast<const char*>(base + ct->pType) + 2 * sizeof(void*);
				if (i == 0)
				{
					strncpy_s(typeName, typeCap, name, _TRUNCATE);
					ok = true;
				}
				if (strcmp(name, ".?AVexception@std@@") == 0 && ct->pdisp < 0) // pdisp >= 0: virtual base, not handled
				{
					const auto* ex = reinterpret_cast<const std::exception*>(obj + ct->mdisp);
					const char* w = ex->what();
					if (w) strncpy_s(what, whatCap, w, _TRUNCATE);
					break;
				}
			}
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
		}
		return ok;
	}

	// Print CPU register values from a CONTEXT structure (x64 only).
	static void writeRegisters(std::ostream& s, CONTEXT* ctx)
	{
		if (!ctx) return;
		s << "------ CPU Registers ------\n";
#if defined(_M_X64) || defined(_M_AMD64)
		s << std::hex << std::uppercase;
		s << "  RAX = 0x" << ctx->Rax << "    RBX = 0x" << ctx->Rbx << "\n";
		s << "  RCX = 0x" << ctx->Rcx << "    RDX = 0x" << ctx->Rdx << "\n";
		s << "  RSI = 0x" << ctx->Rsi << "    RDI = 0x" << ctx->Rdi << "\n";
		s << "  RBP = 0x" << ctx->Rbp << "    RSP = 0x" << ctx->Rsp << "\n";
		s << "  R8  = 0x" << ctx->R8  << "    R9  = 0x" << ctx->R9  << "\n";
		s << "  R10 = 0x" << ctx->R10 << "    R11 = 0x" << ctx->R11 << "\n";
		s << "  R12 = 0x" << ctx->R12 << "    R13 = 0x" << ctx->R13 << "\n";
		s << "  R14 = 0x" << ctx->R14 << "    R15 = 0x" << ctx->R15 << "\n";
		s << "  RIP = 0x" << ctx->Rip << "    EFlags = 0x" << ctx->EFlags << "\n";
		s << std::dec;
#elif defined(_M_IX86)
		s << std::hex << std::uppercase;
		s << "  EAX = 0x" << ctx->Eax << "    EBX = 0x" << ctx->Ebx << "\n";
		s << "  ECX = 0x" << ctx->Ecx << "    EDX = 0x" << ctx->Edx << "\n";
		s << "  ESI = 0x" << ctx->Esi << "    EDI = 0x" << ctx->Edi << "\n";
		s << "  EBP = 0x" << ctx->Ebp << "    ESP = 0x" << ctx->Esp << "\n";
		s << "  EIP = 0x" << ctx->Eip << "    EFlags = 0x" << ctx->EFlags << "\n";
		s << std::dec;
#else
		s << "  (register dump not implemented for this architecture)\n";
#endif
		s << "\n";
	}

	// Print OS version, CPU, memory, etc.
	static void writeSystemInfo(std::ostream& s)
	{
		s << "------ System Information ------\n";

		// OS version via RtlGetVersion (works for Windows 10+, ignoring app compat shims).
		typedef LONG (WINAPI* RtlGetVersionFn)(PRTL_OSVERSIONINFOW);
		HMODULE hNt = GetModuleHandleW(L"ntdll.dll");
		if (hNt)
		{
			RtlGetVersionFn fn = (RtlGetVersionFn)GetProcAddress(hNt, "RtlGetVersion");
			if (fn)
			{
				RTL_OSVERSIONINFOW v = { sizeof(v) };
				if (fn(&v) == 0)
				{
					s << "  OS Version:        Windows " << v.dwMajorVersion << "." << v.dwMinorVersion
					  << " (build " << v.dwBuildNumber << ")\n";
				}
			}
		}

		// CPU/processor info.
		SYSTEM_INFO si = {};
		GetNativeSystemInfo(&si);
		const char* arch = "unknown";
		switch (si.wProcessorArchitecture)
		{
		case PROCESSOR_ARCHITECTURE_AMD64: arch = "x64 (AMD64)"; break;
		case PROCESSOR_ARCHITECTURE_INTEL: arch = "x86"; break;
		case PROCESSOR_ARCHITECTURE_ARM:   arch = "ARM"; break;
		case PROCESSOR_ARCHITECTURE_ARM64: arch = "ARM64"; break;
		}
		s << "  CPU Architecture:  " << arch << "\n";
		s << "  Logical CPUs:      " << si.dwNumberOfProcessors << "\n";
		s << "  Page Size:         " << si.dwPageSize << " bytes\n";

		// Memory info.
		MEMORYSTATUSEX ms = { sizeof(ms) };
		if (GlobalMemoryStatusEx(&ms))
		{
			const ULONGLONG MB = 1024ULL * 1024ULL;
			s << "  Memory Load:       " << ms.dwMemoryLoad << "%\n";
			s << "  Total Physical:    " << (ms.ullTotalPhys / MB) << " MB\n";
			s << "  Available Phys:    " << (ms.ullAvailPhys / MB) << " MB\n";
			s << "  Process Working:   ";
			PROCESS_MEMORY_COUNTERS pmc = {};
			if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc)))
			{
				s << (pmc.WorkingSetSize / MB) << " MB (peak " << (pmc.PeakWorkingSetSize / MB) << " MB)\n";
			}
			else
			{
				s << "(unavailable)\n";
			}
		}
		s << "\n";
	}

	// Print process info: PID, command line, working directory, uptime.
	static void writeProcessInfo(std::ostream& s)
	{
		s << "------ Process Information ------\n";
		s << "  Process ID:        " << GetCurrentProcessId() << "\n";

		char path[MAX_PATH] = {};
		if (GetModuleFileNameA(NULL, path, MAX_PATH))
		{
			s << "  Executable:        " << path << "\n";
		}

		LPSTR cmdLine = GetCommandLineA();
		if (cmdLine)
		{
			s << "  Command Line:      " << cmdLine << "\n";
		}

		char cwd[MAX_PATH] = {};
		if (GetCurrentDirectoryA(MAX_PATH, cwd))
		{
			s << "  Working Dir:       " << cwd << "\n";
		}

		// Process uptime.
		FILETIME creation, exit, kernel, user;
		if (GetProcessTimes(GetCurrentProcess(), &creation, &exit, &kernel, &user))
		{
			FILETIME nowFt;
			GetSystemTimeAsFileTime(&nowFt);
			ULARGE_INTEGER cs, ns;
			cs.LowPart = creation.dwLowDateTime;  cs.HighPart = creation.dwHighDateTime;
			ns.LowPart = nowFt.dwLowDateTime;     ns.HighPart = nowFt.dwHighDateTime;
			ULONGLONG uptime100ns = ns.QuadPart - cs.QuadPart;
			ULONGLONG uptimeSec = uptime100ns / 10000000ULL;
			s << "  Process Uptime:    " << uptimeSec << " seconds\n";
		}
		s << "\n";
	}

	// Print info for a single stack frame: symbol, module, source line.
	static void writeStackFrame(std::ostream& s, HANDLE process, DWORD64 address, int index)
	{
		// Symbol name.
		alignas(SYMBOL_INFO) char buf[sizeof(SYMBOL_INFO) + 256];
		SYMBOL_INFO* symbol = reinterpret_cast<SYMBOL_INFO*>(buf);
		symbol->MaxNameLen = 255;
		symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
		DWORD64 displacement = 0;
		const char* name = "<unknown>";
		if (SymFromAddr(process, address, &displacement, symbol))
		{
			name = symbol->Name;
		}

		// Module name.
		IMAGEHLP_MODULE64 mod = { sizeof(mod) };
		const char* moduleName = "?";
		if (SymGetModuleInfo64(process, address, &mod))
		{
			moduleName = mod.ModuleName;
		}

		// Source file + line.
		IMAGEHLP_LINE64 line = { sizeof(line) };
		DWORD lineDisp = 0;
		bool hasLine = SymGetLineFromAddr64(process, address, &lineDisp, &line) != FALSE;

		s << "    [" << index << "] " << moduleName << "!" << name
		  << " + 0x" << std::hex << displacement << std::dec
		  << " (0x" << std::hex << address << std::dec << ")";
		if (hasLine)
		{
			s << "\n        at " << line.FileName << ":" << line.LineNumber;
		}
		s << "\n";
	}

	// Stack copy of the thread being walked (taken while it was suspended), so the
	// walk sees the stack as it was at the saved context even though the thread runs again.
	static const BYTE*     s_walkCopy = nullptr;
	static DWORD64         s_walkBase = 0;
	static SIZE_T          s_walkLen = 0;

	static BOOL WINAPI readStackMemory(HANDLE process, DWORD64 addr, PVOID buf, DWORD size, LPDWORD read)
	{
		if (addr >= s_walkBase && addr - s_walkBase <= s_walkLen && size <= s_walkLen - (addr - s_walkBase))
		{
			memcpy(buf, s_walkCopy + (addr - s_walkBase), size);
			if (read) *read = size;
			return TRUE;
		}
		SIZE_T n = 0;
		BOOL ok = ReadProcessMemory(process, reinterpret_cast<LPCVOID>(addr), buf, size, &n);
		if (read) *read = static_cast<DWORD>(n);
		return ok;
	}

	// Walk the stack of `thread` (already opened, owned by caller) using the
	// supplied CONTEXT and write frames to `s`. Returns the number of frames
	// emitted. Does not suspend/resume the thread — caller controls lifecycle.
	static int walkThreadStackFromContext(std::ostream& s, HANDLE process, HANDLE thread, CONTEXT ctx)
	{
		STACKFRAME64 frame = {};
		DWORD machine;
#if defined(_M_X64) || defined(_M_AMD64)
		machine = IMAGE_FILE_MACHINE_AMD64;
		frame.AddrPC.Offset    = ctx.Rip;
		frame.AddrFrame.Offset = ctx.Rbp;
		frame.AddrStack.Offset = ctx.Rsp;
#elif defined(_M_IX86)
		machine = IMAGE_FILE_MACHINE_I386;
		frame.AddrPC.Offset    = ctx.Eip;
		frame.AddrFrame.Offset = ctx.Ebp;
		frame.AddrStack.Offset = ctx.Esp;
#else
		machine = IMAGE_FILE_MACHINE_UNKNOWN;
#endif
		frame.AddrPC.Mode    = AddrModeFlat;
		frame.AddrFrame.Mode = AddrModeFlat;
		frame.AddrStack.Mode = AddrModeFlat;

		int idx = 0;
		while (idx < MAX_FRAMES &&
			StackWalk64(machine, process, thread, &frame, &ctx,
				readStackMemory, SymFunctionTableAccess64, SymGetModuleBase64, NULL))
		{
			if (frame.AddrPC.Offset == 0) break;
			writeStackFrame(s, process, frame.AddrPC.Offset, idx);
			++idx;
			// PC in no known module (e.g. a DLL unloaded meanwhile): no unwind data, the rest would be garbage.
			if (!SymGetModuleBase64(process, frame.AddrPC.Offset)) break;
		}
		return idx;
	}

	// Walk one saved thread context. No locals with destructors so it can sit in __try.
	static void walkSavedThread(std::ostream& s, HANDLE process, HANDLE thread, const CONTEXT& ctx, DWORD tid)
	{
		__try
		{
			if (walkThreadStackFromContext(s, process, thread, ctx) == 0)
				s << "  (no frames)\n";
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
			s << "  (exception while walking thread " << tid << ")\n";
		}
	}

#if defined(_M_X64) || defined(_M_AMD64)
	#define SAVED_SP(ctx) static_cast<DWORD64>((ctx).Rsp)
#else
	#define SAVED_SP(ctx) static_cast<DWORD64>((ctx).Esp)
#endif

	// Saved state of the other threads. Static so nothing is allocated while
	// threads are suspended. ponytail: 64 threads max, extra threads are skipped.
	struct OtherThread
	{
		DWORD   tid;
		HANDLE  handle;
		DWORD   error;      // 0 = ok; else the GetLastError() of `failedStep`
		const char* failedStep;
		CONTEXT ctx;
		SIZE_T  copyLen;    // bytes of stack copied, starting at the saved Rsp/Esp
	};
	static const int    kMaxOtherThreads = 64;
	static const SIZE_T kStackCopyMax = 64 * 1024;
	static OtherThread s_otherThreads[kMaxOtherThreads];
	// kMaxOtherThreads * kStackCopyMax, VirtualAlloc'd in setup() (pages are only
	// committed to physical memory when written).
	static BYTE* s_stackCopies = nullptr;

	// Dump a DbgHelp stack trace for every thread in the process except
	// `excludeTid`. Symbols must already be initialized.
	//
	// Phase 1 suspends each thread and only snapshots its CONTEXT (syscalls
	// only: no heap, no loader, no DbgHelp), phase 2 resumes them all, phase 3
	// walks and symbolizes. Symbolizing allocates and may take the loader lock;
	// doing that while a thread is suspended deadlocks if the suspended thread
	// owned the heap or loader lock. A thread runs again before its stack is walked, so
	// phase 1 also copies its stack (up to 64 KB from SP) and phase 3 walks that copy.
	// Frames beyond the copy are read live (walking is guarded by __try).
	static void writeAllOtherThreadsStacks(std::ostream& s, HANDLE process, DWORD excludeTid)
	{
		const DWORD pid = GetCurrentProcessId();
		int count = 0;

		// Phase 0: collect thread ids (the snapshot allocates; nothing suspended yet).
		HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
		if (snap == INVALID_HANDLE_VALUE)
		{
			s << "  (CreateToolhelp32Snapshot failed: " << GetLastError() << ")\n";
			return;
		}
		THREADENTRY32 te = {};
		te.dwSize = sizeof(te);
		if (Thread32First(snap, &te))
		{
			do {
				if (te.dwSize >= FIELD_OFFSET(THREADENTRY32, th32OwnerProcessID) + sizeof(te.th32OwnerProcessID) &&
					te.th32OwnerProcessID == pid && te.th32ThreadID != excludeTid &&
					count < kMaxOtherThreads)
				{
					s_otherThreads[count++].tid = te.th32ThreadID;
				}
				te.dwSize = sizeof(te);
			} while (Thread32Next(snap, &te));
		}
		CloseHandle(snap);

		// Phase 1: suspend + snapshot context. Syscalls only.
		for (int i = 0; i < count; ++i)
		{
			OtherThread& t = s_otherThreads[i];
			t.error = 0;
			t.failedStep = nullptr;
			t.copyLen = 0;
			t.ctx.ContextFlags = CONTEXT_FULL;
			t.handle = OpenThread(THREAD_GET_CONTEXT | THREAD_SUSPEND_RESUME | THREAD_QUERY_INFORMATION, FALSE, t.tid);
			if (!t.handle)
			{
				t.error = GetLastError(); t.failedStep = "OpenThread";
			}
			else if (SuspendThread(t.handle) == static_cast<DWORD>(-1))
			{
				t.error = GetLastError(); t.failedStep = "SuspendThread";
			}
			else if (!GetThreadContext(t.handle, &t.ctx))
			{
				t.error = GetLastError(); t.failedStep = "GetThreadContext";
				ResumeThread(t.handle);
			}
			else
			{
				// Copy the stack (Rsp up to the end of its committed region, capped) while
				// the thread is frozen. VirtualQuery/ReadProcessMemory: syscalls, no heap.
				t.copyLen = 0;
				const DWORD64 sp = SAVED_SP(t.ctx);
				MEMORY_BASIC_INFORMATION mbi;
				if (s_stackCopies && VirtualQuery(reinterpret_cast<LPCVOID>(sp), &mbi, sizeof(mbi)) &&
					mbi.State == MEM_COMMIT)
				{
					SIZE_T len = reinterpret_cast<DWORD64>(mbi.BaseAddress) + mbi.RegionSize - sp;
					if (len > kStackCopyMax) len = kStackCopyMax;
					SIZE_T got = 0;
					if (ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<LPCVOID>(sp),
						s_stackCopies + static_cast<SIZE_T>(i) * kStackCopyMax, len, &got))
						t.copyLen = got;
				}
				continue; // still suspended, resumed in phase 2
			}
		}

		// Phase 2: resume everything that is still suspended.
		for (int i = 0; i < count; ++i)
			if (s_otherThreads[i].handle && !s_otherThreads[i].error)
				ResumeThread(s_otherThreads[i].handle);

		// Phase 3: symbolize.
		for (int i = 0; i < count; ++i)
		{
			OtherThread& t = s_otherThreads[i];
			s << "--- Thread " << t.tid << " ---\n";
			if (t.error)
				s << "  (" << t.failedStep << " failed: " << t.error << ")\n";
			else
			{
				s_walkCopy = s_stackCopies + static_cast<SIZE_T>(i) * kStackCopyMax;
				s_walkBase = SAVED_SP(t.ctx);
				s_walkLen = t.copyLen;
				walkSavedThread(s, process, t.handle, t.ctx, t.tid);
				s_walkLen = 0;
			}
			s << "\n";
			if (t.handle) CloseHandle(t.handle);
		}

		if (count == 0)
			s << "  (no other threads)\n";
	}

	/// <summary>
	/// Calls the private function of the public class
	/// </summary>
	class ExeptionHandlerInternal
	{
	public:
		static void onException(EXCEPTION_POINTERS* pExceptionPointers)
		{
			ExceptionHandler::onException(pExceptionPointers);
		}
		// The stack-overflow worker takes over ownership of the crash.
		static void takeOverCrash(DWORD faultingTid)
		{
			InterlockedExchange(&ExceptionHandler::s_crashOwnerTid, static_cast<long>(GetCurrentThreadId()));
			s_crashThreadId = faultingTid;
		}
		static ExceptionHandler& getInstance()
		{
			return ExceptionHandler::instance();
		}
		static void setLastExceptionPointers(EXCEPTION_POINTERS* p)
		{
			ExceptionHandler::s_lastExceptionPointers = p;
		}
	};

	// Storage for a copy of exception info captured inside the SEH filter.
	// EXCEPTION_POINTERS stack memory becomes invalid after the __except block
	// returns, so we must copy the EXCEPTION_RECORD and CONTEXT.
	static EXCEPTION_RECORD  s_capturedRecord;
	static CONTEXT           s_capturedContext;
	static EXCEPTION_POINTERS s_capturedPointers;

	// Last C++ exception captured at the std::terminate entry point.
	static std::exception_ptr s_capturedCxxException;

	static int captureCurrentContextFilter(EXCEPTION_POINTERS* p)
	{
		// Copy the exception info so it survives past the __except return.
		if (p && p->ExceptionRecord) s_capturedRecord  = *p->ExceptionRecord;
		if (p && p->ContextRecord)   s_capturedContext = *p->ContextRecord;
		s_capturedPointers.ExceptionRecord = (p && p->ExceptionRecord) ? &s_capturedRecord  : nullptr;
		s_capturedPointers.ContextRecord   = (p && p->ContextRecord)   ? &s_capturedContext : nullptr;
		ExeptionHandlerInternal::setLastExceptionPointers(&s_capturedPointers);

		return EXCEPTION_EXECUTE_HANDLER;
	}


	ExceptionHandler::ExceptionHandler()
		: m_exeptionCallback(nullptr)
	{

	}
	ExceptionHandler::~ExceptionHandler()
	{

	}

	ExceptionHandler& ExceptionHandler::instance()
	{
		static ExceptionHandler instance;
		return instance;
	}

	void ExceptionHandler::setup(const std::string& crashExportPath)
	{
		// Reserve 256KB of guaranteed stack for the SEH filter so that
		// stack overflow crashes can run the handler (DbgHelp + iostreams
		// are stack-hungry) with sufficient room.
		// Preload dbgcore.dll (MiniDumpWriteDump's backend) now, so the crash
		// path never has to LoadLibrary while another thread may hold the loader lock.
		LoadLibraryW(L"dbgcore.dll");
		s_stackCopies = static_cast<BYTE*>(VirtualAlloc(nullptr, kMaxOtherThreads * kStackCopyMax,
			MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)); // other-thread stack copies, see writeAllOtherThreadsStacks
		GetModuleFileNameW(NULL, s_exePathW, MAX_PATH); // for the dump helper relaunch

		ULONG stackGuarantee = 256 * 1024;
		SetThreadStackGuarantee(&stackGuarantee);

		// Force termination-on-corruption so heap corruption surfaces as a
		// deterministic STATUS_HEAP_CORRUPTION rather than silent damage.
		//
		// Note what this flag does NOT do: it makes the heap manager fail
		// *fast*. RtlReportFatalFailure tears the process down without walking
		// the SEH chain, so SetUnhandledExceptionFilter never runs for this
		// crash class. Only the vectored handler below sees it — which is why
		// heap corruption is handled there, not in the UEF.
		HeapSetInformation(GetProcessHeap(),
			HeapEnableTerminationOnCorruption,
			nullptr, 0);

		// Windows Structured Exception Handling.
		// SetUnhandledExceptionFilter runs only when no handler in the chain
		// caught the exception. Some host runtimes (e.g. CLR, certain CRT
		// versions) install handlers that catch stack overflow first, so we
		// also register a Vectored Exception Handler which runs *before*
		// any SEH frame.
		SetUnhandledExceptionFilter(ExceptionHandlerCallback);
		AddVectoredExceptionHandler(1, [](EXCEPTION_POINTERS* p) -> LONG {
			// Handled here rather than in the UEF: both of these crash classes
			// never reach SetUnhandledExceptionFilter.
			//  - Stack overflow: some host runtimes (CLR, certain CRT versions)
			//    install SEH frames that swallow it first.
			//  - Heap corruption: HeapEnableTerminationOnCorruption makes the
			//    heap manager fail fast, bypassing the SEH chain entirely.
			// Everything else continues down the normal chain to the UEF.
			if (!p || !p->ExceptionRecord)
				return EXCEPTION_CONTINUE_SEARCH;

			const DWORD code = p->ExceptionRecord->ExceptionCode;

			if (code == EXCEPTION_STACK_OVERFLOW)
			{
				_resetstkoflw();
				ExeptionHandlerInternal::onException(p);
				exitCrashedProcess();
			}

			if (code == STATUS_HEAP_CORRUPTION)
			{
				// The process heap is known-broken. onException and everything
				// below it must stay allocation-free; see generateCrashDump.
				ExeptionHandlerInternal::onException(p);
				exitCrashedProcess();
			}

			return EXCEPTION_CONTINUE_SEARCH;
		});

		// Signal handlers — only for signals that aren't naturally handled by SEH.
		// On MSVC, registering handlers for SIGSEGV/SIGILL/SIGFPE causes the CRT
		// to install a SEH-to-signal translator that runs BEFORE our SEH filter,
		// losing the original EXCEPTION_RECORD information. Let SEH handle those
		// natively. Keep handlers for the explicitly-raised signals.
		signal(SIGINT, &abortHandle);
		signal(SIGTERM, &abortHandle);
		signal(SIGBREAK, &abortHandle);
		signal(SIGABRT, &abortHandle);
		signal(SIGABRT_COMPAT, &abortHandle);

		// C++ exception handlers
		std::set_terminate(&ExceptionHandler::onTerminate);

		// Windows-specific handlers
		_set_purecall_handler(&ExceptionHandler::onPureCall);
		_set_invalid_parameter_handler(&ExceptionHandler::onInvalidParameter);
		std::set_new_handler(&ExceptionHandler::onNewFailure);
		// Note: Buffer security checks (/GS) are enabled by default in MSVC

		// Disable Windows error dialog boxes
		SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);

		ExceptionHandler& handler = ExceptionHandler::instance();
		handler.m_crashExportPath = crashExportPath;
		handler.buildCrashPaths();
	}

	void ExceptionHandler::setExceptionCallback(ExceptionCallback callback)
	{
		ExceptionHandler::instance().m_exeptionCallback = callback;
	}
	void ExceptionHandler::setApplicationInfo(const std::string& name,
											  const std::string& version)
	{
		ExceptionHandler& inst = ExceptionHandler::instance();
		inst.m_appName    = name;
		inst.m_appVersion = version;
	}
	void ExceptionHandler::terminate()
	{
		ExceptionHandler::onTerminate();
	}

	void ExceptionHandler::setExitCode(int code) { s_exitCode = code; }
	int ExceptionHandler::getExitCode() { return s_exitCode; }
	void ExceptionHandler::setTimestampedReportNames(bool enable) { s_timestampedNames = enable; }
	const char* ExceptionHandler::getLastReportPath() { return instance().m_stackPath; }
	const char* ExceptionHandler::getLastDumpPath() { return instance().m_dumpPath; }

	void ExceptionHandler::report(const std::string& reason)
	{
		// Called from the callback (or otherwise while this thread owns the crash):
		// the report is already written, just leave.
		if (s_crashOwnerTid == static_cast<long>(GetCurrentThreadId()))
			exitCrashedProcess();
		if (!tryAcquireCrashLock())
		{
			waitForWinnerThenExit();
		}
		strncpy_s(s_reportReason, sizeof(s_reportReason), reason.empty() ? "(no reason given)" : reason.c_str(), _TRUNCATE);
		captureCurrentContext();
		onTerminate();
	}

	bool ExceptionHandler::tryAcquireCrashLock()
	{
		// Use InterlockedCompareExchange to ensure only one thread handles the crash
		if (InterlockedCompareExchange(&s_crashFlag, 1, 0) != 0)
			return false;
		InterlockedExchange(&s_crashOwnerTid, static_cast<long>(GetCurrentThreadId()));
		s_crashThreadId = GetCurrentThreadId();
		return true;
	}

	void ExceptionHandler::invokeCallback()
	{
		if (!m_exeptionCallback)
			return;
		s_inCallback = true;
		try {
			(*m_exeptionCallback)();
		}
		catch (...) {
			// Prevent callback exceptions from interfering with crash handling
		}
		s_inCallback = false;
	}

	// Context shared with worker thread used for stack-overflow handling.
	struct StackOverflowWorkerCtx
	{
		EXCEPTION_POINTERS* pExceptionPointers;
		HANDLE doneEvent;
		DWORD faultingTid;
	};

	static DWORD WINAPI stackOverflowWorker(LPVOID param)
	{
		auto* ctx = static_cast<StackOverflowWorkerCtx*>(param);
		// Report the real exception (EXCEPTION_STACK_OVERFLOW + context) from this
		// clean stack; the faulting thread stays parked in onException meanwhile.
		ExeptionHandlerInternal::setLastExceptionPointers(ctx->pExceptionPointers);
		// This thread now owns the crash, so onTerminate doesn't re-acquire the lock.
		ExeptionHandlerInternal::takeOverCrash(ctx->faultingTid);
		SetEvent(ctx->doneEvent);
		// onTerminate writes report + dump and doesn't return.
		ExceptionHandler::terminate();
		return 0;
	}

	void ExceptionHandler::onException(EXCEPTION_POINTERS* pExceptionPointers)
	{
		//STACK_WATCHER_FUNC;

		// Ensure only one thread processes the crash
		if (!tryAcquireCrashLock())
		{
			// Another thread is already reporting. Give it time to finish and
			// end the process, then leave — but never park forever: an unbounded
			// wait wedges the entire process if the winner dies before exiting.
			waitForWinnerThenExit();
		}

		// Stack overflow needs a fresh thread with a clean stack — DbgHelp
		// and iostreams use too much stack to run reliably on the faulting thread.
		const bool isStackOverflow = pExceptionPointers &&
			pExceptionPointers->ExceptionRecord &&
			pExceptionPointers->ExceptionRecord->ExceptionCode == EXCEPTION_STACK_OVERFLOW;

		if (isStackOverflow)
		{
			StackOverflowWorkerCtx ctx;
			ctx.pExceptionPointers = pExceptionPointers;
			ctx.doneEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
			ctx.faultingTid = GetCurrentThreadId();
			HANDLE hThread = CreateThread(nullptr, 0, stackOverflowWorker, &ctx, 0, nullptr);
			if (hThread)
			{
				// Bounded wait: the worker normally never returns (it calls
				// exit()), so this is purely a safety net. An unbounded wait
				// here means any stall in the worker hangs the crashing process
				// forever — worse than shipping a partial report.
				WaitForSingleObject(hThread, kLoserWaitMs + 30000);
				CloseHandle(hThread);
			}
			if (ctx.doneEvent) CloseHandle(ctx.doneEvent);
			// If the worker finished, the process is already gone. Belt and braces:
			exitCrashedProcess();
		}

		// Save exception pointers so saveStackTrace can include the full
		// crash context (registers, exception cause, etc.). Report and dump
		// are written in onTerminate (this thread owns the crash, so it skips the lock).
		s_lastExceptionPointers = pExceptionPointers;
		onTerminate();
	}
	[[noreturn]]
	void ExceptionHandler::onTerminate()
	{
		//STACK_WATCHER_FUNC;

		// Only try to acquire the lock if this thread doesn't already own the crash
		// (another thread being in the handler must not let us skip the lock).
		const bool alreadyInHandler = (s_crashOwnerTid == static_cast<long>(GetCurrentThreadId()));
		// Entered (terminate(), std::terminate, ...) from inside the exception callback:
		// the report is already written, just leave.
		if (alreadyInHandler && s_inCallback)
			exitCrashedProcess();
		if (!alreadyInHandler &&!tryAcquireCrashLock())
		{
			// Another thread is already reporting. Give it time to finish and
			// end the process, then leave; see the note in onException.
			waitForWinnerThenExit();
		}

		// Capture the active C++ exception so we can include its what() message in
		// the crash report. Only the lock winner may write it.
		s_capturedCxxException = std::current_exception();

		ExceptionHandler& inst = ExceptionHandler::instance();

		// Decide the file names once per crash, here on the reporting thread's
		// (possibly clean) stack, so dump and text share the timestamp.
		if (s_timestampedNames)
			inst.applyTimestampedPaths();

		// If we're not coming from onException, capture the current context.
		if (!alreadyInHandler)
			captureCurrentContext();

		// Note: don't consume std::current_exception() here — saveStackTrace()
		// reads it to include the what() message in the report.

		// Text report FIRST, dump second: MiniDumpWriteDump suspends every thread
		// and can hang forever if one of them held a lock it needs. The report
		// must already be on disk by then. Exception: with a corrupt heap the rich
		// report may fail-fast the process, so there the (allocation-free) minimal
		// report is written, then the dump, then the rich report.
		// Stack overflow gets the same order: the rich report can block on a heap
		// lock the faulting thread held, and the losing-thread timeouts must not
		// cost us the dump.
		const DWORD code = (s_lastExceptionPointers && s_lastExceptionPointers->ExceptionRecord)
			? s_lastExceptionPointers->ExceptionRecord->ExceptionCode : 0;
		const bool dumpFirst = code == STATUS_HEAP_CORRUPTION || code == EXCEPTION_STACK_OVERFLOW;
		inst.saveStackTrace(s_lastExceptionPointers, dumpFirst);
		if (!dumpFirst)
			inst.generateCrashDump(s_lastExceptionPointers);

		// Flush all output streams
		std::fflush(stdout);
		std::fflush(stderr);
		std::cout.flush();
		std::cerr.flush();

		inst.invokeCallback();

		// TerminateProcess drops buffered output the callback wrote to stdio.
		std::fflush(stdout);
		std::fflush(stderr);
		std::cout.flush();
		std::cerr.flush();

		exitCrashedProcess();
	}

	void ExceptionHandler::onPureCall()
	{
		if (!tryAcquireCrashLock())
		{
			// Bounded park, then leave; see the note in onException.
			waitForWinnerThenExit();
		}

		std::fprintf(stderr, "Pure virtual function call detected\n");
		captureCurrentContext();
		onTerminate();
	}

	void ExceptionHandler::onInvalidParameter(const wchar_t* expression, const wchar_t* function,
		const wchar_t* file, unsigned int line, uintptr_t pReserved)
	{
		(void)expression;
		(void)file;
		(void)line;
		(void)pReserved;

		if (!tryAcquireCrashLock())
		{
			// Bounded park, then leave; see the note in onException.
			waitForWinnerThenExit();
		}

		std::fprintf(stderr, "Invalid parameter detected in function %S\n", function ? function : L"unknown");
		captureCurrentContext();
		onTerminate();
	}

	void ExceptionHandler::onNewFailure()
	{
		// Nested allocation failures while reporting must throw bad_alloc (caught
		// by the __except in saveStackTrace) instead of re-entering this handler.
		std::set_new_handler(nullptr);
		if (!tryAcquireCrashLock())
			waitForWinnerThenExit();

		std::fprintf(stderr, "Memory allocation failure: new handler called\n");
		captureCurrentContext();
		onTerminate();
	}

	// ---- Dump helper -------------------------------------------------------
	// MiniDumpWriteDump in the crashed process can deadlock on the loader lock
	// (it suspends the other threads, one of which may hold it). So the dump is
	// written by a relaunched copy of the app's own exe, which attaches to the
	// crashed process: "<exe> --crashreport-dump-helper <pid> <tid> <waiterTid> <excPtrsHex> "<dump>"".
	// The static initializer below runs before the app's own globals and main().
	static const wchar_t kHelperArg[] = L"--crashreport-dump-helper";
	static const size_t kHelperArgLen = (sizeof(kHelperArg) / sizeof(wchar_t)) - 1;
	static const DWORD kHelperTimeoutMs = 60000;

	// Runs in the helper process; returns its exit code.
	static int runDumpHelper(DWORD pid, DWORD tid, DWORD waiterTid, ULONGLONG excPtrs, const wchar_t* dumpPath)
	{
		SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
		HANDLE hTarget = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ | PROCESS_VM_OPERATION | PROCESS_DUP_HANDLE, FALSE, pid);
		if (!hTarget)
			return 2;

		// Freeze the target so its module list cannot change while writing.
		// The thread waiting for us stays running so its timeout can still fire.
		HANDLE threads[1024];
		int nThreads = 0;
		HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
		if (snap != INVALID_HANDLE_VALUE)
		{
			THREADENTRY32 te = { sizeof(te) };
			for (BOOL ok = Thread32First(snap, &te); ok && nThreads < 1024; ok = Thread32Next(snap, &te))
			{
				if (te.th32OwnerProcessID != pid || te.th32ThreadID == waiterTid)
					continue;
				HANDLE h = OpenThread(THREAD_SUSPEND_RESUME, FALSE, te.th32ThreadID);
				if (!h)
					continue;
				if (SuspendThread(h) == (DWORD)-1)
					CloseHandle(h);
				else
					threads[nThreads++] = h;
			}
			CloseHandle(snap);
		}

		MINIDUMP_EXCEPTION_INFORMATION mei;
		mei.ThreadId = tid;
		mei.ExceptionPointers = reinterpret_cast<EXCEPTION_POINTERS*>(static_cast<uintptr_t>(excPtrs));
		mei.ClientPointers = TRUE;

		int result = 3;
		for (int attempt = 0; attempt < 3 && result != 0; ++attempt)
		{
			HANDLE hFile = CreateFileW(dumpPath, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
			if (hFile == INVALID_HANDLE_VALUE)
				continue;
			if (MiniDumpWriteDump(hTarget, pid, hFile, MiniDumpNormal, excPtrs ? &mei : NULL, NULL, NULL))
				result = 0;
			CloseHandle(hFile);
		}

		for (int i = 0; i < nThreads; ++i)
		{
			ResumeThread(threads[i]);
			CloseHandle(threads[i]);
		}
		CloseHandle(hTarget);
		return result;
	}

	// init_seg applies to objects defined AFTER the pragma, so only the helper
	// initializer below (and anything later in this file) uses the early "lib" segment.
#pragma warning(suppress: 4073)
#pragma init_seg(lib)
	static const bool s_helperModeCheck = []() {
		// Only the first argument after the exe path counts, so an app argument
		// that merely contains the text cannot trigger helper mode.
		const wchar_t* p = GetCommandLineW();
		if (*p == L'"') { for (++p; *p && *p != L'"'; ++p) {} if (*p) ++p; }
		else { while (*p && *p != L' ') ++p; }
		while (*p == L' ') ++p;
		if (wcsncmp(p, kHelperArg, kHelperArgLen) == 0 && p[kHelperArgLen] == L' ')
		{
			unsigned long pid = 0, tid = 0, waiter = 0;
			unsigned long long addr = 0;
			wchar_t path[MAX_PATH] = {};
			p += kHelperArgLen;
			if (swscanf_s(p, L" %lu %lu %lu %llx \"%259[^\"]\"", &pid, &tid, &waiter, &addr, path, (unsigned)MAX_PATH) == 5)
				ExitProcess(static_cast<UINT>(runDumpHelper(pid, tid, waiter, addr, path)));
			ExitProcess(1);
		}
		return false;
	}();

	// Old in-process dump; fallback when the helper cannot be launched.
	static void dumpInProcess(const char* dumpPath, EXCEPTION_POINTERS* pExceptionPointers)
	{
		HANDLE hDumpFile = CreateFileA(dumpPath, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
		if (hDumpFile == INVALID_HANDLE_VALUE)
			return;
		MINIDUMP_EXCEPTION_INFORMATION minidumpInfo;
		minidumpInfo.ThreadId = s_crashThreadId;
		minidumpInfo.ExceptionPointers = pExceptionPointers;
		minidumpInfo.ClientPointers = FALSE;
		MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), hDumpFile, MiniDumpNormal,
			pExceptionPointers ? &minidumpInfo : NULL, NULL, NULL);
		CloseHandle(hDumpFile);
	}

	void ExceptionHandler::generateCrashDump(EXCEPTION_POINTERS* pExceptionPointers)
	{
		// Allocation-free from here on. This runs with a possibly-corrupt heap
		// (heap corruption is one of the crashes we must report), so every path
		// was pre-built in setup() and we only call Win32 with fixed buffers.
		// A single std::string temporary here destructs into RtlFreeHeap, which
		// re-detects the damaged arena and terminates the process mid-handler.
		if (m_dumpPath[0] == '\0')
			return;

		CreateDirectoryA(m_exportDir, NULL);

		// Preferred: let a relaunched copy of this exe write the dump (see above).
		if (s_exePathW[0] != L'\0')
		{
			wchar_t dumpW[MAX_PATH];
			wchar_t cmd[2 * MAX_PATH + 128];
			if (MultiByteToWideChar(CP_ACP, 0, m_dumpPath, -1, dumpW, MAX_PATH) &&
				swprintf_s(cmd, L"\"%s\" %s %lu %lu %lu %llx \"%s\"", s_exePathW, kHelperArg,
					GetCurrentProcessId(), s_crashThreadId, GetCurrentThreadId(),
					static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(pExceptionPointers)), dumpW) > 0)
			{
				STARTUPINFOW si = { sizeof(si) };
				PROCESS_INFORMATION pi = {};
				if (CreateProcessW(s_exePathW, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi))
				{
					CloseHandle(pi.hThread);
					if (WaitForSingleObject(pi.hProcess, kHelperTimeoutMs) != WAIT_OBJECT_0)
						TerminateProcess(pi.hProcess, 1);
					CloseHandle(pi.hProcess);
					return;
				}
			}
		}
		dumpInProcess(m_dumpPath, pExceptionPointers);
	}
	// Minimal, allocation-free crash report.
	//
	// Nothing in here touches the heap: fixed stack buffers, manual integer
	// formatting, CaptureStackBackTrace (which writes into a caller-provided
	// array) and raw WriteFile. No STL, no DbgHelp — DbgHelp allocates
	// internally, so it cannot be trusted once the heap is corrupt.
	//
	// Addresses are unsymbolicated. That is acceptable: the .dmp written just
	// before this carries the symbols, and an unsymbolicated report is still
	// vastly better than the empty file we used to produce.
	void ExceptionHandler::saveMinimalStackTrace(EXCEPTION_POINTERS* pExceptionPointers)
	{
		if (m_stackPath[0] == '\0')
			return;

		CreateDirectoryA(m_exportDir, NULL);

		HANDLE file = CreateFileA(m_stackPath, GENERIC_WRITE, 0, NULL,
			CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
		if (file == INVALID_HANDLE_VALUE)
			return;

		// Local helpers; no captures, so no allocation.
		struct W
		{
			HANDLE h;
			void str(const char* s) const
			{
				DWORD len = 0, written = 0;
				while (s[len]) ++len;
				WriteFile(h, s, len, &written, NULL);
			}
			void hex(ULONG64 v) const
			{
				char buf[19];
				buf[0] = '0'; buf[1] = 'x';
				for (int i = 0; i < 16; ++i)
					buf[2 + i] = "0123456789ABCDEF"[(v >> ((15 - i) * 4)) & 0xF];
				buf[18] = '\0';
				str(buf);
			}
			void dec(ULONG64 v) const
			{
				char buf[21];
				int i = 20;
				buf[i--] = '\0';
				if (v == 0) buf[i--] = '0';
				while (v) { buf[i--] = static_cast<char>('0' + (v % 10)); v /= 10; }
				str(buf + i + 1);
			}
		};
		const W w{ file };

		w.str("================================================================\r\n");
		w.str("                  CRASH REPORT (MINIMAL)\r\n");
		w.str("================================================================\r\n");
		w.str("The full report was not produced (e.g. the process heap was\r\n");
		w.str("unusable, or it did not finish). Addresses below are unsymbolicated; load the .dmp\r\n");
		w.str("next to this file in a debugger to resolve them.\r\n\r\n");

		w.str("Crashed Thread ID:   "); w.dec(s_crashThreadId); w.str("\r\n");
		if (s_reportReason[0]) { w.str("Exception Text:      "); w.str(s_reportReason); w.str("\r\n"); }

		if (pExceptionPointers && pExceptionPointers->ExceptionRecord)
		{
			const EXCEPTION_RECORD* rec = pExceptionPointers->ExceptionRecord;
			w.str("Exception Code:      "); w.hex(rec->ExceptionCode); w.str("\r\n");
			w.str("Exception Address:   "); w.hex((ULONG64)rec->ExceptionAddress); w.str("\r\n");

			// For AV and heap corruption the parameters carry the faulting
			// address and the access type - the most useful fields we have.
			for (DWORD i = 0; i < rec->NumberParameters && i < EXCEPTION_MAXIMUM_PARAMETERS; ++i)
			{
				w.str("  Parameter["); w.dec(i); w.str("]:     ");
				w.hex(rec->ExceptionInformation[i]); w.str("\r\n");
			}
		}

		w.str("\r\n------ Return Addresses ------\r\n");
		void* frames[MAX_FRAMES];
		const WORD count = CaptureStackBackTrace(0, MAX_FRAMES, frames, NULL);
		for (WORD i = 0; i < count; ++i)
		{
			w.str("  ["); w.dec(i); w.str("] "); w.hex((ULONG64)frames[i]); w.str("\r\n");
		}

		w.str("================================================================\r\n");

		FlushFileBuffers(file);
		CloseHandle(file);
	}

	void ExceptionHandler::saveStackTrace(EXCEPTION_POINTERS* pExceptionPointers, bool dumpBeforeRichReport)
	{
		// Write the allocation-free report first. If the rich report below
		// succeeds it overwrites this file; if the heap is too broken for STL or
		// DbgHelp, this is what survives. Previously that case produced nothing.
		saveMinimalStackTrace(pExceptionPointers);
		if (dumpBeforeRichReport)
			generateCrashDump(pExceptionPointers);

		// The rich body allocates, so a corrupt heap can fault or fastfail
		// inside it. Contain that here rather than losing the whole report.
		__try
		{
			saveStackTraceRich(pExceptionPointers);
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
			// Minimal report is already on disk; nothing further is safe to do.
		}
	}

	void ExceptionHandler::saveStackTraceRich(EXCEPTION_POINTERS* pExceptionPointers)
	{
		//STACK_WATCHER_FUNC;
		// Paths are pre-built (see buildCrashPaths); no allocation needed here.
		CreateDirectoryA(m_exportDir, NULL);
		std::stringstream stream;

		// === Header: banner ===
		stream << "================================================================\n";
		stream << "                       CRASH REPORT\n";
		stream << "================================================================\n";
		stream << "Timestamp:           " << getCurrentDateTime() << "\n";
		stream << "Crashed Thread ID:   " << s_crashThreadId << "\n";

		if (s_abortSignal != 0)
			stream << "Signal:              " << s_abortSignal
				   << " (" << abortSignalToString(s_abortSignal) << ")\n";
		stream << "\n";

		// === Application Information (user-supplied) ===
		if (!m_appName.empty() || !m_appVersion.empty())
		{
			stream << "------ Application Information ------\n";
			if (!m_appName.empty())
				stream << "  Name:              " << m_appName << "\n";
			if (!m_appVersion.empty())
				stream << "  Version:           " << m_appVersion << "\n";
			stream << "\n";
		}

		// === CrashReport library version (always present) ===
		stream << "------ CrashReport Library ------\n";
		stream << "  Name:              " << LibraryInfo::name << "\n";
		stream << "  Version:           " << LibraryInfo::version.toString() << "\n";
		stream << "  Build Type:        " << LibraryInfo::buildTypeStr << "\n";
		stream << "  Compiler:          " << LibraryInfo::compiler
			   << " " << LibraryInfo::compilerVersion << "\n";
		stream << "  Compilation Date:  " << LibraryInfo::compilationDate
			   << " " << LibraryInfo::compilationTime << "\n";
		stream << "\n";

		// === Exception details (cause of crash) ===
		writeExceptionInfo(stream, pExceptionPointers);

		// === Process info ===
		writeProcessInfo(stream);

		// === System info ===
		writeSystemInfo(stream);

		// === Last C++ exception (if applicable) ===
		// Use the exception captured at the start of onTerminate, since
		// std::current_exception() may be empty by the time we get here.
		std::exception_ptr exptr = s_capturedCxxException
			? s_capturedCxxException
			: std::current_exception();
		if (exptr)
		{
			stream << "------ C++ Exception ------\n";
			try {
				std::rethrow_exception(exptr);
			}
			catch (const std::exception& ex) {
				stream << "  Type:    std::exception (or derived)\n";
				stream << "  what():  " << ex.what() << "\n";
			}
			catch (...) {
				stream << "  Type:    unknown (non-std::exception)\n";
			}
			stream << "\n";
		}
		else if (pExceptionPointers && pExceptionPointers->ExceptionRecord &&
			pExceptionPointers->ExceptionRecord->ExceptionCode == 0xE06D7363)
		{
			// Uncaught C++ exception that reached the unhandled exception filter:
			// there is no active exception to rethrow, so decode the record.
			char typeName[256], what[512];
			stream << "------ C++ Exception ------\n";
			if (decodeCxxException(pExceptionPointers->ExceptionRecord, typeName, sizeof(typeName), what, sizeof(what)))
			{
				stream << "  Type:    " << typeName << "\n";
				if (what[0])
					stream << "  what():  " << what << "\n";
				else
					stream << "  (not derived from std::exception)\n";
			}
			else
				stream << "  (could not decode exception record)\n";
			stream << "\n";
		}

		// === CPU registers at crash ===
		if (pExceptionPointers && pExceptionPointers->ContextRecord)
		{
			writeRegisters(stream, pExceptionPointers->ContextRecord);
		}

		// === DbgHelp stack trace ===
		HANDLE process = GetCurrentProcess();
		SymSetOptions(SYMOPT_LOAD_LINES | SYMOPT_DEFERRED_LOADS | SYMOPT_UNDNAME);

		// Build a symbol search path that includes the EXE directory, the
		// build directory (where MSVC writes PDBs by default), and any path
		// from the _NT_SYMBOL_PATH environment variable.
		std::string searchPath;
		char exePath[MAX_PATH] = {};
		if (GetModuleFileNameA(NULL, exePath, MAX_PATH))
		{
			std::string dir = exePath;
			size_t slash = dir.find_last_of('\\');
			if (slash != std::string::npos)
			{
				searchPath = dir.substr(0, slash);
				// Also try parent directory (build/Release -> build/)
				size_t parentSlash = searchPath.find_last_of('\\');
				if (parentSlash != std::string::npos)
				{
					searchPath += ";" + searchPath.substr(0, parentSlash);
				}
			}
		}
		char ntSymPath[1024] = {};
		if (GetEnvironmentVariableA("_NT_SYMBOL_PATH", ntSymPath, sizeof(ntSymPath)) > 0)
		{
			if (!searchPath.empty()) searchPath += ";";
			searchPath += ntSymPath;
		}
		// SymInitialize can fail under DLL load/unload churn (module enumeration
		// races). Retry; the last attempt defers module loading and refreshes.
		bool symOk = false;
		DWORD symErr = 0;
		for (int attempt = 0; attempt < 3 && !symOk; ++attempt)
		{
			const BOOL invade = attempt < 2;
			symOk = SymInitialize(process, searchPath.empty() ? NULL : searchPath.c_str(), invade) != FALSE;
			if (symOk && !invade)
				symOk = SymRefreshModuleList(process) != FALSE;
			if (!symOk)
			{
				symErr = GetLastError();
				SymCleanup(process);
				Sleep(20);
			}
		}

		stream << "------ Stack Trace (DbgHelp) ------\n";
		if (!symOk)
			stream << "(SymInitialize failed: " << symErr << " - function names may be missing)\n";
		stream << "Thread ID: " << s_crashThreadId << "\n";

		if (pExceptionPointers && pExceptionPointers->ContextRecord)
		{
			// Walk the stack starting from the exception's CONTEXT (more accurate
			// for SEH crashes — gives the original frame, not the handler's).
			CONTEXT ctx = *pExceptionPointers->ContextRecord;
			STACKFRAME64 frame = {};
			DWORD machine;
#if defined(_M_X64) || defined(_M_AMD64)
			machine = IMAGE_FILE_MACHINE_AMD64;
			frame.AddrPC.Offset    = ctx.Rip;
			frame.AddrFrame.Offset = ctx.Rbp;
			frame.AddrStack.Offset = ctx.Rsp;
#elif defined(_M_IX86)
			machine = IMAGE_FILE_MACHINE_I386;
			frame.AddrPC.Offset    = ctx.Eip;
			frame.AddrFrame.Offset = ctx.Ebp;
			frame.AddrStack.Offset = ctx.Esp;
#else
			machine = IMAGE_FILE_MACHINE_UNKNOWN;
#endif
			frame.AddrPC.Mode    = AddrModeFlat;
			frame.AddrFrame.Mode = AddrModeFlat;
			frame.AddrStack.Mode = AddrModeFlat;

			HANDLE thread = GetCurrentThread();
			int idx = 0;
			while (idx < MAX_FRAMES &&
				StackWalk64(machine, process, thread, &frame, &ctx,
					NULL, SymFunctionTableAccess64, SymGetModuleBase64, NULL))
			{
				if (frame.AddrPC.Offset == 0) break;
				writeStackFrame(stream, process, frame.AddrPC.Offset, idx);
				++idx;
			}
		}
		else
		{
			// Fallback: capture from current location.
			void* stack[MAX_FRAMES];
			WORD frames = CaptureStackBackTrace(0, MAX_FRAMES, stack, NULL);
			for (WORD i = 0; i < frames; i++)
			{
				writeStackFrame(stream, process, (DWORD64)stack[i], i);
			}
		}

		// === DbgHelp stack traces for all other threads ===
		stream << "\n------ Stack Traces (All Other Threads) ------\n";
		writeAllOtherThreadsStacks(stream, process, GetCurrentThreadId());

		SymCleanup(process);

		// === StackWatcher trace ===
		stream << "\n------ Stack Trace (StackWatcher) ------\n"
			   << StackWatcher::toString();

		stream << "================================================================\n";
		stream << "                    END OF CRASH REPORT\n";
		stream << "================================================================\n";

		std::cout << stream.str();

		std::ofstream outFile(m_stackPath);
		if (!outFile.is_open())
			return;

		outFile << stream.str();
		outFile.close();
	}
	std::string ExceptionHandler::getExeName() const
	{
		// Explicitly the ...A variant: the Win32 string width has nothing to do
		// with the Qt version, and the previous #if branch wrote through a
		// dangling pointer into an undersized buffer, then read `path`
		// uninitialised — producing dumps literally named ".dmp".
		char path[MAX_PATH] = {};
		const DWORD n = GetModuleFileNameA(NULL, path, MAX_PATH);
		if (n == 0 || n >= MAX_PATH)
			return "unknown";

		std::string executableName(path, n);
		size_t lastSlashPos = executableName.find_last_of("\\/");
		if (lastSlashPos != std::string::npos) {
			executableName = executableName.substr(lastSlashPos + 1);
		}
		return executableName;
	}

	void ExceptionHandler::buildCrashPaths()
	{
		// Runs in setup(), while the heap is still healthy. After this the
		// crash path only reads these buffers.
		const std::string exeName = getExeName();

		// Truncation means we cannot form a valid path; leave the buffers empty
		// so the handler skips the write rather than writing somewhere wrong.
		// Margin covers the timestamped form "_yyyyMMdd-HHmmss_<pid>_stack.txt".
		if (m_crashExportPath.size() + exeName.size() + 48 > MAX_PATH)
			return;

		strncpy_s(m_exportDir, m_crashExportPath.c_str(), _TRUNCATE);
		strncpy_s(m_exeName, exeName.c_str(), _TRUNCATE);

		const std::string dump  = m_crashExportPath + "\\" + exeName + ".dmp";
		const std::string stack = m_crashExportPath + "\\" + exeName + "_stack.txt";
		strncpy_s(m_dumpPath,  dump.c_str(),  _TRUNCATE);
		strncpy_s(m_stackPath, stack.c_str(), _TRUNCATE);
	}

	// Called once per crash (from tryAcquireCrashLock) when timestamped names are
	// enabled. Allocation-free: fixed buffers, _snprintf_s with _TRUNCATE (does not
	// raise the invalid-parameter handler on truncation).
	void ExceptionHandler::applyTimestampedPaths()
	{
		if (m_dumpPath[0] == '\0')
			return;
		SYSTEMTIME t;
		GetLocalTime(&t);
		char stamp[64];
		_snprintf_s(stamp, sizeof(stamp), _TRUNCATE, "%04u%02u%02u-%02u%02u%02u_%lu",
			t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, GetCurrentProcessId());
		_snprintf_s(m_dumpPath, kPathSize, _TRUNCATE, "%s\\%s_%s.dmp", m_exportDir, m_exeName, stamp);
		_snprintf_s(m_stackPath, kPathSize, _TRUNCATE, "%s\\%s_%s_stack.txt", m_exportDir, m_exeName, stamp);
	}

	LONG WINAPI ExceptionHandlerCallback(EXCEPTION_POINTERS* pExceptionPointers)
	{
		// Stack overflow needs special handling: reset the guard page so
		// the handler can use the stack reserved by SetThreadStackGuarantee.
		if (pExceptionPointers &&
			pExceptionPointers->ExceptionRecord &&
			pExceptionPointers->ExceptionRecord->ExceptionCode == EXCEPTION_STACK_OVERFLOW)
		{
			_resetstkoflw();
		}

		// Generate crash dump and handle the exception
		ExeptionHandlerInternal::onException(pExceptionPointers);
		// This line is never reached due to exit() in onException
		return EXCEPTION_EXECUTE_HANDLER;
	}
}