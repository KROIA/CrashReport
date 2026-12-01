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
		static void setExceptionCallback(ExceptionCallback callback);

		// Optional: attach application/caller-library metadata to every crash
		// report. Both fields are free-form strings and appear in the
		// "Application Information" section at the top of the report.
		static void setApplicationInfo(const std::string& name,
									   const std::string& version);

		static void terminate();
	private:
		static void onException(_EXCEPTION_POINTERS* pExceptionPointers);
		static void onTerminate();
		static void onPureCall();
		static void onInvalidParameter(const wchar_t* expression, const wchar_t* function,
			const wchar_t* file, unsigned int line, uintptr_t pReserved);
		static void onNewFailure();

		void generateCrashDump(_EXCEPTION_POINTERS* pExceptionPointers);
		void saveStackTrace(_EXCEPTION_POINTERS* pExceptionPointers = nullptr);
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
		std::string m_appName;
		std::string m_appVersion;
		ExceptionCallback m_exeptionCallback = nullptr;
		static volatile long s_crashFlag;
		static volatile long s_insideCrashHandler;
		static _EXCEPTION_POINTERS* s_lastExceptionPointers;
	};
}