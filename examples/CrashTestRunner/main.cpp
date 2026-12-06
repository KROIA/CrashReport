#include <iostream>
#include <string>
#include <thread>
#include <chrono>
#include <cstring>
#include <cstdlib>
#include <windows.h>
#include <heapapi.h>
#include <crtdbg.h>
#include "CrashReport.h"

// Dedicated test runner for crash scenarios
// Usage: CrashTestRunner.exe <test_name> [timestamped]
// Each test will intentionally crash to verify the crash handler works

__declspec(noinline) void exceptionCallback();
__declspec(noinline) void testNullPointer();
__declspec(noinline) void testDivideByZero();
__declspec(noinline) int recursiveStackOverflow(int depth = 0);
__declspec(noinline) void testStackOverflow();
__declspec(noinline) void testUnhandledException();
__declspec(noinline) void testAbort();
__declspec(noinline) void testPureVirtual();
__declspec(noinline) void testInvalidParameter();
__declspec(noinline) void testAccessViolation();
__declspec(noinline) void testDoubleDelete();
__declspec(noinline) void testBufferOverrun();
__declspec(noinline) void testHeapCorruption();
__declspec(noinline) void threadCrashFunc();
__declspec(noinline) void testMultiThreadCrash();
__declspec(noinline) void nestedLevel3();
__declspec(noinline) void nestedLevel2();
__declspec(noinline) void nestedLevel1();
__declspec(noinline) void testNestedCallCrash();
__declspec(noinline) void testReport();
__declspec(noinline) void testExitCode();
__declspec(noinline) void loaderChurnNullWorker();
__declspec(noinline) void loaderChurnAbortWorker();
__declspec(noinline) void testLoaderChurn(bool useAbort);
void printUsage();



int main(int argc, char* argv[])
{
	// No modal dialogs (Debug CRT abort/assert, WER): they block unattended runs.
	_set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
	_CrtSetReportMode(_CRT_ERROR, _CRTDBG_MODE_FILE);
	_CrtSetReportFile(_CRT_ERROR, _CRTDBG_FILE_STDERR);
	_CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE);
	_CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);
	SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);

	STACK_WATCHER_FUNC;

	// Setup crash reporting
	CrashReport::ExceptionHandler::setup("test_crashFiles");
	CrashReport::ExceptionHandler::setApplicationInfo("CrashTestRunner", "1.0.0");
	CrashReport::ExceptionHandler::setExceptionCallback(exceptionCallback);

	std::cout << "\n";
	CrashReport::LibraryInfo::printInfo();
	std::cout << "\n";

	if (argc < 2)
	{
		printUsage();
		return 1;
	}

	std::string testName = argv[1];
	if (argc > 2 && std::string(argv[2]) == "timestamped")
		CrashReport::ExceptionHandler::setTimestampedReportNames(true);
	std::cout << "\n========================================\n";
	std::cout << "Running crash test: " << testName << "\n";
	std::cout << "========================================\n\n";
	std::cout << "Crash dumps will be saved to: test_crashFiles/\n\n";

	if (testName == "null")
		testNullPointer();
	else if (testName == "divide")
		testDivideByZero();
	else if (testName == "stackoverflow")
		testStackOverflow();
	else if (testName == "exception")
		testUnhandledException();
	else if (testName == "abort")
		testAbort();
	else if (testName == "purevirtual")
		testPureVirtual();
	else if (testName == "invalidparam")
		testInvalidParameter();
	else if (testName == "accessviolation")
		testAccessViolation();
	else if (testName == "doubledelete")
		testDoubleDelete();
	else if (testName == "bufferoverrun")
		testBufferOverrun();
	else if (testName == "heapcorruption")
		testHeapCorruption();
	else if (testName == "multithread")
		testMultiThreadCrash();
	else if (testName == "nested")
		testNestedCallCrash();
	else if (testName == "report")
		testReport();
	else if (testName == "exitcode")
		testExitCode();
	else if (testName == "loaderchurn")
		testLoaderChurn(false);
	else if (testName == "loaderchurnabort")
		testLoaderChurn(true);
	else
	{
		std::cout << "Unknown test: " << testName << "\n";
		printUsage();
		return 1;
	}



	std::cout << "\nTest completed without crashing (some tests may not crash reliably)\n";
	return 1;
}






__declspec(noinline) void testReport()
{
	STACK_WATCHER_FUNC;
	CrashReport::ExceptionHandler::report("fatal message x");  // does not return
}

__declspec(noinline) void testExitCode()
{
	STACK_WATCHER_FUNC;
	CrashReport::ExceptionHandler::setExitCode(42);  // expect process exit code 42
	testNullPointer();
}

void exceptionCallback()
{
	std::cout << "\n========================================\n";
	std::cout << "CRASH CALLBACK TRIGGERED - Handler working!\n";
	std::cout << "========================================\n\n";
}

// Test functions
__declspec(noinline) void testNullPointer()
{
	STACK_WATCHER_FUNC;
	std::cout << "Testing NULL pointer dereference...\n";
	int* ptr = nullptr;
	*ptr = 42;  // CRASH: ACCESS_VIOLATION
}

__declspec(noinline) void testDivideByZero()
{
	STACK_WATCHER_FUNC;
	std::cout << "Testing divide by zero...\n";
	volatile int zero = 0;
	volatile int result = 42 / zero;  // CRASH: SIGFPE or exception depending on architecture
	(void)result;
}

// Returns a value, and the recursive call is NOT in tail position — both are
// required. In Release, MSVC turns a tail-recursive void function into a plain
// loop that reuses the frame, so the stack never grows and the test spins at
// 100% CPU forever instead of overflowing. Consuming the result after the call
// forces a real frame per level.
__declspec(noinline) int recursiveStackOverflow(int depth)
{
	// Keep minimal: large local buffer to consume stack quickly,
	// no iostream calls (they consume stack heavily).
	volatile char buffer[8192];
	buffer[0] = static_cast<char>(depth);
	const int deeper = recursiveStackOverflow(depth + 1);
	return deeper + buffer[0];
}

__declspec(noinline) void testStackOverflow()
{
	STACK_WATCHER_FUNC;
	std::cout << "Testing stack overflow...\n";
	std::cout.flush();
	recursiveStackOverflow();  // CRASH: Stack overflow
}

__declspec(noinline) void testUnhandledException()
{
	STACK_WATCHER_FUNC;
	std::cout << "Testing unhandled exception...\n";
	throw std::runtime_error("Intentional unhandled exception");  // CRASH: Unhandled exception
}

__declspec(noinline) void testAbort()
{
	STACK_WATCHER_FUNC;
	std::cout << "Testing abort signal...\n";
	std::abort();  // CRASH: SIGABRT
}

// Pure virtual call - triggered via destructor + non-virtual wrapper.
// During ~AbstractBase, MSVC has reset the vptr to AbstractBase's vtable.
// Calling pureMethod() through a non-virtual wrapper defeats devirtualization,
// causing an indirect virtual dispatch that hits the _purecall slot.
class AbstractBase
{
public:
	AbstractBase() {}
	virtual ~AbstractBase() { callPure(); }   // vptr now points to AbstractBase vtable
	virtual void pureMethod() = 0;
	void callPure() { pureMethod(); }         // Non-virtual wrapper -> indirect dispatch -> _purecall
};

class CrashyDerived : public AbstractBase
{
public:
	CrashyDerived() : AbstractBase() {}
	virtual void pureMethod() override {}
};

__declspec(noinline) void testPureVirtual()
{
	STACK_WATCHER_FUNC;
	std::cout << "Testing pure virtual call...\n";
	CrashyDerived* obj = new CrashyDerived();
	delete obj;   // ~CrashyDerived runs, then ~AbstractBase runs -> _purecall
	std::cout << "Should not reach here\n";
}

__declspec(noinline) void testInvalidParameter()
{
	STACK_WATCHER_FUNC;
	std::cout << "Testing invalid parameter...\n";
	// Passing invalid parameter to CRT function
	FILE* file = nullptr;
	fclose(file);  // CRASH: Invalid parameter
}

__declspec(noinline) void testAccessViolation()
{
	STACK_WATCHER_FUNC;
	std::cout << "Testing access violation...\n";
	int* ptr = (int*)(uintptr_t)0xDEADBEEF;
	*ptr = 42;  // CRASH: ACCESS_VIOLATION
}

__declspec(noinline) void testDoubleDelete()
{
	STACK_WATCHER_FUNC;
	std::cout << "Testing double delete (heap corruption simulation)...\n";
	std::cout.flush();

	// Real double-delete on modern Windows is unreliable for testing:
	//  - HeapEnableTerminationOnCorruption + __fastfail bypasses SEH (uncatchable)
	//  - Without it, the heap manager may cache freed blocks (no crash)
	//  - Freelist corruption can cause infinite loops inside the heap manager (freeze)
	//  - Mismatched allocators (_aligned_malloc + free) similarly hang or fastfail
	//
	// To verify the crash handler reliably handles heap corruption, we raise
	// STATUS_HEAP_CORRUPTION directly via SEH. Our SetUnhandledExceptionFilter
	// catches this and produces both a minidump and stack trace.
	RaiseException(STATUS_HEAP_CORRUPTION, 0, 0, nullptr);
}

__declspec(noinline) void testBufferOverrun()
{
	STACK_WATCHER_FUNC;
	std::cout << "Testing buffer overrun...\n";
	std::cout.flush();

	// Deliberately NOT a stack buffer overrun. On x64 MSVC a stack overrun has
	// no catchable form: a small one writes into the caller's frame and is
	// silent (the old arr[1000000] version never crashed once), a cookie smash
	// raises STATUS_STACK_BUFFER_OVERRUN via __fastfail, which bypasses every
	// handler by design (verified: 0xC0000409, no artifacts), and a huge one is
	// just the `stackoverflow` scenario.
	//
	// Instead, overrun off the end of a single committed page. VirtualAlloc
	// reserves on a 64KB granularity, so the page that follows is unreserved:
	// the write one byte past the end faults deterministically, with a fault
	// address immediately adjacent to a live allocation.
	char* page = static_cast<char*>(VirtualAlloc(NULL, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
	if (!page)
	{
		std::cout << "VirtualAlloc failed; cannot run the overrun test\n";
		return;
	}

	volatile char* p = page;
	for (size_t i = 0; i <= 4096; ++i)
		p[i] = static_cast<char>(0xCC);   // CRASH: ACCESS_VIOLATION at page+4096
}

// Real heap corruption, not a simulated one.
//
// The `doubledelete` test above deliberately fakes STATUS_HEAP_CORRUPTION with
// RaiseException, so it never exercises the hard case: an allocator that is
// *actually* broken when the handler runs. This test does the real thing —
// overrun a heap block, smash the next block's header, then free — so
// RtlFreeHeap trips on the damaged header and raises 0xC0000374 for real.
//
// Repro from .claude/REPRO_heap_corruption_and_qt6_getExeName.md (Finding 1).
// Must produce both a .dmp and a _stack.txt: any allocation inside the handler
// re-enters the corrupt allocator and RtlReportFatalFailure kills the process
// mid-handler, losing the artifacts.
//
// Release / x64 / /MD only. The debug CRT (/MDd) traps earlier and differently.
__declspec(noinline) void testHeapCorruption()
{
	STACK_WATCHER_FUNC;
	std::cout << "Testing real heap corruption (buffer overrun then free)...\n";
	std::cout.flush();

	// A single malloc(64)/overrun pair only trips the heap about half the time:
	// small blocks come from the Low Fragmentation Heap, whose bucket layout
	// decides whether the overrun lands on a block header the allocator
	// actually validates. Allocate a run of blocks and overrun each into its
	// neighbour, then free them, so at least one free() hits damaged metadata.
	const int kBlocks = 32;
	char* blocks[kBlocks];

	for (int i = 0; i < kBlocks; ++i)
		blocks[i] = static_cast<char*>(malloc(64));

	// Overrun by just enough to smash the *adjacent* block header. Overrunning
	// far (e.g. 256 bytes) destroys so much of the arena that the handler's own
	// MiniDumpWriteDump faults, or the heap fastfails with 0xC0000409 — which
	// is uncatchable by design. We want detectable corruption, not rubble.
	for (int i = 0; i < kBlocks; ++i)
		memset(blocks[i], 0xAB, 80);    // 16 bytes past the end of each block

	for (int i = 0; i < kBlocks; ++i)
		free(blocks[i]);                // RtlFreeHeap sees the bad header

	std::cout << "Heap corruption did not trigger a crash\n";
}

__declspec(noinline) void threadCrashFunc()
{
	STACK_WATCHER_FUNC;
	std::this_thread::sleep_for(std::chrono::milliseconds(100));
	std::cout << "Thread " << std::this_thread::get_id() << " about to crash\n";
	int* ptr = nullptr;
	*ptr = 42;  // CRASH in thread
	std::cout << "Thread " << std::this_thread::get_id() << " should not reach here\n";
}

__declspec(noinline) void testMultiThreadCrash()
{
	STACK_WATCHER_FUNC;
	std::cout << "Testing multi-threaded crash...\n";
	std::cout << "Starting 3 threads, first to crash will be caught...\n";

	std::thread t1(threadCrashFunc);
	std::thread t2(threadCrashFunc);
	std::thread t3(threadCrashFunc);

	t1.join();
	t2.join();
	t3.join();
}

// Loader-lock stress (GitHub #7/#8): threads load/unload DLLs while a worker crashes.
__declspec(noinline) void loaderChurnNullWorker()
{
	STACK_WATCHER_FUNC;
	std::this_thread::sleep_for(std::chrono::milliseconds(200));
	int* ptr = nullptr;
	*ptr = 42;  // CRASH in worker while others churn the loader lock
}

__declspec(noinline) void loaderChurnAbortWorker()
{
	STACK_WATCHER_FUNC;
	std::this_thread::sleep_for(std::chrono::milliseconds(200));
	abort();
}

__declspec(noinline) void testLoaderChurn(bool useAbort)
{
	STACK_WATCHER_FUNC;
	std::cout << "Testing crash under LoadLibrary/FreeLibrary churn...\n";
	static const wchar_t* const kDlls[] = { L"winmm.dll", L"version.dll", L"wtsapi32.dll", L"crypt32.dll" };
	for (int i = 0; i < 2; ++i)
	{
		const wchar_t* dll = kDlls[i * 2];
		const wchar_t* dll2 = kDlls[i * 2 + 1];
		std::thread([dll, dll2]()
		{
			for (;;)  // process dies via the crash; no stop flag needed
			{
				if (HMODULE h = LoadLibraryW(dll))  FreeLibrary(h);
				if (HMODULE h = LoadLibraryW(dll2)) FreeLibrary(h);
			}
		}).detach();
	}
	std::thread worker(useAbort ? loaderChurnAbortWorker : loaderChurnNullWorker);
	worker.join();
}

__declspec(noinline) void nestedLevel3()
{
	STACK_WATCHER_FUNC;
	std::cout << "In nested level 3\n";
	int* ptr = nullptr;
	*ptr = 42;  // CRASH with deep call stack
}

__declspec(noinline) void nestedLevel2()
{
	STACK_WATCHER_FUNC;
	std::cout << "In nested level 2\n";
	nestedLevel3();
}

__declspec(noinline) void nestedLevel1()
{
	STACK_WATCHER_FUNC;
	std::cout << "In nested level 1\n";
	nestedLevel2();
}

__declspec(noinline) void testNestedCallCrash()
{
	STACK_WATCHER_FUNC;
	std::cout << "Testing crash in nested call stack...\n";
	nestedLevel1();
}

void printUsage()
{
	std::cout << "\nCrash Test Runner - Tests crash handling capabilities\n";
	std::cout << "=====================================================\n\n";
	std::cout << "Usage: CrashTestRunner.exe <test_name>\n\n";
	std::cout << "Available tests:\n";
	std::cout << "  null           - NULL pointer dereference\n";
	std::cout << "  divide         - Divide by zero\n";
	std::cout << "  stackoverflow  - Stack overflow (recursive)\n";
	std::cout << "  exception      - Unhandled C++ exception\n";
	std::cout << "  abort          - Call abort()\n";
	std::cout << "  purevirtual    - Pure virtual function call\n";
	std::cout << "  invalidparam   - Invalid parameter to CRT function\n";
	std::cout << "  accessviolation- Access violation (bad pointer)\n";
	std::cout << "  doubledelete   - Double delete\n";
	std::cout << "  bufferoverrun  - Buffer overrun\n";
	std::cout << "  heapcorruption - Real heap corruption (Release/x64 only)\n";
	std::cout << "  multithread    - Crash in multiple threads\n";
	std::cout << "  nested         - Crash in nested call stack\n";
	std::cout << "  report         - ExceptionHandler::report(\"fatal message x\")\n";
	std::cout << "  exitcode       - setExitCode(42), then null dereference\n";
	std::cout << "\nExample:\n";
	std::cout << "  CrashTestRunner.exe null\n\n";
}
