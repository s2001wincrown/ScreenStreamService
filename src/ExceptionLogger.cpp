#include "ExceptionLogger.h"
#include <windows.h>
#include <dbghelp.h>
#include <cstdarg>
#include <cstdio>
#include <cwchar>
#include <stdlib.h>
#include <strsafe.h>

#pragma comment(lib, "dbghelp.lib")

namespace {
constexpr size_t kPathLength = MAX_PATH * 2;
wchar_t g_logPath[kPathLength]{};
wchar_t g_dumpPath[kPathLength]{};
LONG g_handlerActive = 0;

void WriteLine(HANDLE file, const char* format, ...) {
	char line[512]{};
	va_list arguments;
	va_start(arguments, format);
	const int length = vsnprintf_s(line, _countof(line), _TRUNCATE, format, arguments);
	va_end(arguments);
	if (length <= 0) return;

	DWORD written = 0;
	WriteFile(file, line, static_cast<DWORD>(length), &written, nullptr);
	static constexpr char newline[] = "\r\n";
	WriteFile(file, newline, sizeof(newline) - 1, &written, nullptr);
}

void WriteFaultModule(HANDLE file, DWORD64 address) {
	MEMORY_BASIC_INFORMATION memory{};
	if (VirtualQuery(reinterpret_cast<LPCVOID>(address), &memory, sizeof(memory)) == 0 ||
		!memory.AllocationBase) {
		WriteLine(file, "  module=unknown");
		return;
	}

	char modulePath[MAX_PATH]{};
	const DWORD length = GetModuleFileNameA(
		static_cast<HMODULE>(memory.AllocationBase), modulePath, _countof(modulePath));
	if (length == 0 || length >= _countof(modulePath)) {
		WriteLine(file, "  module base=0x%016llX offset=0x%llX",
			static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(memory.AllocationBase)),
			static_cast<unsigned long long>(address - reinterpret_cast<uintptr_t>(memory.AllocationBase)));
		return;
	}

	WriteLine(file, "  module=%s base=0x%016llX offset=0x%llX", modulePath,
		static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(memory.AllocationBase)),
		static_cast<unsigned long long>(address - reinterpret_cast<uintptr_t>(memory.AllocationBase)));
}

LONG WINAPI OnUnhandledException(EXCEPTION_POINTERS* exception) {
	HANDLE dump = CreateFileW(g_dumpPath, GENERIC_WRITE, FILE_SHARE_READ, nullptr,
		CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (dump != INVALID_HANDLE_VALUE) {
		MINIDUMP_EXCEPTION_INFORMATION info{};
		info.ThreadId = GetCurrentThreadId();
		info.ExceptionPointers = exception;
		info.ClientPointers = FALSE;
		const BOOL succeeded = MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(),
			dump, MiniDumpNormal, exception ? &info : nullptr, nullptr, nullptr);
		const DWORD error = succeeded ? ERROR_SUCCESS : GetLastError();
		FlushFileBuffers(dump);
		CloseHandle(dump);

		HANDLE log = CreateFileW(g_logPath, FILE_APPEND_DATA,
			FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
			FILE_ATTRIBUTE_NORMAL, nullptr);
		if (log != INVALID_HANDLE_VALUE) {
			WriteLine(log, "Unhandled exception minidump %s: %s (error=%lu)",
				succeeded ? "written" : "failed", g_dumpPath, error);
			FlushFileBuffers(log);
			CloseHandle(log);
		}
	}
	return EXCEPTION_EXECUTE_HANDLER;
}

LONG CALLBACK OnFirstChanceException(EXCEPTION_POINTERS* exception) {
	if (!exception || !exception->ExceptionRecord || !exception->ContextRecord ||
		exception->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION)
		return EXCEPTION_CONTINUE_SEARCH;
	if (InterlockedCompareExchange(&g_handlerActive, 1, 0) != 0)
		return EXCEPTION_CONTINUE_SEARCH;

	HANDLE file = CreateFileW(g_logPath, FILE_APPEND_DATA,
		FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
		FILE_ATTRIBUTE_NORMAL, nullptr);
	if (file != INVALID_HANDLE_VALUE) {
		const EXCEPTION_RECORD* record = exception->ExceptionRecord;
		SYSTEMTIME time{};
		GetLocalTime(&time);
		WriteLine(file, "[%04u-%02u-%02u %02u:%02u:%02u.%03u] First-chance access violation; pid=%lu; thread=%lu; code=0x%08lX; address=0x%016llX",
			time.wYear, time.wMonth, time.wDay, time.wHour, time.wMinute,
			time.wSecond, time.wMilliseconds, GetCurrentProcessId(),
			GetCurrentThreadId(), record->ExceptionCode,
			static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(record->ExceptionAddress)));
		if (record->NumberParameters >= 2) {
			const char* operation = record->ExceptionInformation[0] == 0 ? "read" :
				record->ExceptionInformation[0] == 1 ? "write" :
				record->ExceptionInformation[0] == 8 ? "execute" : "unknown";
			WriteLine(file, "  operation=%s; target=0x%016llX", operation,
				static_cast<unsigned long long>(record->ExceptionInformation[1]));
		}
#if defined(_M_X64)
		const DWORD64 instructionPointer = exception->ContextRecord->Rip;
		const DWORD64 stackPointer = exception->ContextRecord->Rsp;
		const DWORD64 framePointer = exception->ContextRecord->Rbp;
#elif defined(_M_IX86)
		const DWORD64 instructionPointer = exception->ContextRecord->Eip;
		const DWORD64 stackPointer = exception->ContextRecord->Esp;
		const DWORD64 framePointer = exception->ContextRecord->Ebp;
#else
		const DWORD64 instructionPointer = reinterpret_cast<uintptr_t>(record->ExceptionAddress);
		const DWORD64 stackPointer = 0;
		const DWORD64 framePointer = 0;
#endif
		WriteLine(file, "  registers: IP=0x%016llX SP=0x%016llX BP=0x%016llX",
			static_cast<unsigned long long>(instructionPointer),
			static_cast<unsigned long long>(stackPointer),
			static_cast<unsigned long long>(framePointer));
		WriteFaultModule(file, instructionPointer);
		WriteLine(file, "  a minidump will be written if this exception is unhandled");
		WriteLine(file, "");
		FlushFileBuffers(file);
		CloseHandle(file);
	}

	InterlockedExchange(&g_handlerActive, 0);
	return EXCEPTION_CONTINUE_SEARCH;
}

bool SetLogPath() {
	wchar_t directory[kPathLength]{};
	DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", directory,
		static_cast<DWORD>(_countof(directory)));
	if (length > 0 && length < static_cast<DWORD>(_countof(directory))) {
		if (FAILED(StringCchCatW(directory, _countof(directory), L"\\ScreenStream")))
			return false;
		if (!CreateDirectoryW(directory, nullptr) && GetLastError() != ERROR_ALREADY_EXISTS)
			directory[0] = L'\0';
	} else {
		directory[0] = L'\0';
	}

	if (directory[0] == L'\0') {
		length = GetModuleFileNameW(nullptr, directory, static_cast<DWORD>(_countof(directory)));
		if (length == 0 || length >= static_cast<DWORD>(_countof(directory))) return false;
		wchar_t* separator = wcsrchr(directory, L'\\');
		if (!separator) return false;
		*separator = L'\0';
	}

	if (FAILED(StringCchPrintfW(g_logPath, _countof(g_logPath),
		L"%s\\ScreenStream-crash.log", directory)))
		return false;
	return SUCCEEDED(StringCchPrintfW(g_dumpPath, _countof(g_dumpPath),
		L"%s\\ScreenStream-crash-%lu.dmp", directory, GetCurrentProcessId()));
}
}

bool ExceptionLogger::Install() {
	if (!SetLogPath()) return false;

	if (!AddVectoredExceptionHandler(1, OnFirstChanceException))
		return false;
	SetUnhandledExceptionFilter(OnUnhandledException);
	return true;
}
