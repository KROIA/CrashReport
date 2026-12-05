#pragma once
#include "CrashReport_base.h"
#include <string>
#include <cstddef>
#include <cstdint>

struct _EXCEPTION_POINTERS;

namespace CrashReport
{
	class ExeptionHandlerInternal;
	class CRASH_REPORT_API ExceptionHandler
	{
		friend ExeptionHandlerInternal;
		ExceptionHandler();
		~ExceptionHandler();

		static ExceptionHandler& instance();
	public:
		typedef void (*ExceptionCallback)(void);

		static void setup(const std::string& crashExportPath);
		// The callback runs after the report and dump; the process is then ended
		// with TerminateProcess, so the callback must flush/close its own files
		// (stdout/stderr are flushed again after it returns).
		static void setExceptionCallback(ExceptionCallback callback);

		// Optional: attach application/caller-library metadata to every crash
		// report. Both fields are free-form strings and appear in the
		// "Application Information" section at the top of the report.
		static void setApplicationInfo(const std::string& name,
									   const std::string& version);

		static void terminate();

		// Exit code of the process after a crash report (default 1). The process
		// is ended with TerminateProcess, so no static destructors / atexit run.
		static void setExitCode(int code);
		static int getExitCode();

		// Opt-in (default off): name the files <exe>_<yyyyMMdd-HHmmss>_<pid>_stack.txt
		// and .dmp so a second crash does not overwrite the first. Default names
		// are <exe>_stack.txt and <exe>.dmp.
		static void setTimestampedReportNames(bool enable);
		// Default names before a crash; with timestamped names enabled the
		// timestamped paths are only valid after a crash has been reported.
		static const char* getLastReportPath();
		static const char* getLastDumpPath();

		// Write a full crash report (reason as exception text, StackWatcher
		// section, dump) from the current context, then end the process with the
		// exit code. For fatal conditions that bypass the handlers, e.g. call it
		// from a Qt message handler on QtFatalMsg. Does not return.
		[[noreturn]] static void report(const std::string& reason);
	private:
		static void onException(_EXCEPTION_POINTERS* pExceptionPointers);
		static void onTerminate();
		static void onPureCall();
		static void onInvalidParameter(const wchar_t* expression, const wchar_t* function,
			const wchar_t* file, unsigned int line, uintptr_t pReserved);
		static void onNewFailure();

		void generateCrashDump(_EXCEPTION_POINTERS* pExceptionPointers);
		// dumpBeforeRichReport: write the dump right after the minimal report
		// (heap corruption, where the rich report may fail-fast the process).
		void saveStackTrace(_EXCEPTION_POINTERS* pExceptionPointers = nullptr, bool dumpBeforeRichReport = false);
		void invokeCallback();
		// Switches m_dumpPath / m_stackPath to the timestamped names.
		void applyTimestampedPaths();
		// Allocation-free minimal report: exception code, faulting address and a
		// raw return-address list. Written before the rich report is attempted so
		// that something survives if the heap is too broken for DbgHelp or STL.
		void saveMinimalStackTrace(_EXCEPTION_POINTERS* pExceptionPointers);
		// Rich report body. Split out so saveStackTrace can wrap it in SEH — the
		// body uses STL and DbgHelp, both of which allocate.
		void saveStackTraceRich(_EXCEPTION_POINTERS* pExceptionPointers);
		std::string getExeName() const;
		// Fills m_exportDir / m_dumpPath / m_stackPath. Called from setup(),
		// while the process is still healthy.
		void buildCrashPaths();
		static bool tryAcquireCrashLock();

		std::string m_crashExportPath;

		// Crash-path buffers. Built once in setup() so that the handler never
		// has to touch the allocator — the heap may already be corrupt by the
		// time it runs, and a single free() in there is fatal (0xC0000374
		// re-detected by RtlFreeHeap -> RtlReportFatalFailure).
		static constexpr size_t kPathSize = 260; // == MAX_PATH
		char m_exportDir[kPathSize] = {};
		char m_dumpPath[kPathSize] = {};
		char m_stackPath[kPathSize] = {};
		char m_exeName[kPathSize] = {};
		std::string m_appName;
		std::string m_appVersion;
		ExceptionCallback m_exeptionCallback = nullptr;
		static volatile long s_crashFlag;
		// Id of the thread that owns the crash (0 = none); see tryAcquireCrashLock.
		static volatile long s_crashOwnerTid;
		static int s_exitCode;
		static bool s_timestampedNames;
		static _EXCEPTION_POINTERS* s_lastExceptionPointers;
	};
}