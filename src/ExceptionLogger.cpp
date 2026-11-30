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
constexpr DWORD kMaximumFrames = 32;
wchar_t g_logPath[kPathLength]{};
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

BOOL CALLBACK ReadMemory(HANDLE process, DWORD64 address, PVOID buffer,
						 DWORD size, LPDWORD bytesRead) {
	SIZE_T bytesTransferred = 0;
	const BOOL succeeded = ReadProcessMemory(process,
		reinterpret_cast<LPCVOID>(address), buffer, size, &bytesTransferred);
	if (bytesRead) *bytesRead = static_cast<DWORD>(bytesTransferred);
	return succeeded;
}

void WriteStack(HANDLE file, const EXCEPTION_POINTERS* exception) {
	CONTEXT context = *exception->ContextRecord;
	STACKFRAME64 frame{};
	DWORD machineType = 0;
#if defined(_M_X64)
	machineType = IMAGE_FILE_MACHINE_AMD64;
	frame.AddrPC.Offset = context.Rip;
	frame.AddrFrame.Offset = context.Rbp;
	frame.AddrStack.Offset = context.Rsp;
#elif defined(_M_IX86)
	machineType = IMAGE_FILE_MACHINE_I386;
	frame.AddrPC.Offset = context.Eip;
	frame.AddrFrame.Offset = context.Ebp;
	frame.AddrStack.Offset = context.Esp;
#else
	WriteLine(file, "Stack walking is unsupported for this architecture.");
	return;
#endif
	frame.AddrPC.Mode = AddrModeFlat;
	frame.AddrFrame.Mode = AddrModeFlat;
	frame.AddrStack.Mode = AddrModeFlat;

	HANDLE process = GetCurrentProcess();
	HANDLE thread = GetCurrentThread();
	for (DWORD index = 0; index < kMaximumFrames; ++index) {
		if (!StackWalk64(machineType, process, thread, &frame, &context,
				ReadMemory, SymFunctionTableAccess64, SymGetModuleBase64, nullptr))
			break;
		if (frame.AddrPC.Offset == 0) break;
		char symbolBuffer[sizeof(SYMBOL_INFO) + MAX_SYM_NAME]{};
		auto* symbol = reinterpret_cast<SYMBOL_INFO*>(symbolBuffer);
		symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
		symbol->MaxNameLen = MAX_SYM_NAME;
		DWORD64 displacement = 0;
		if (SymFromAddr(process, frame.AddrPC.Offset, &displacement, symbol)) {
			WriteLine(file, "  #%02lu 0x%016llX %s+0x%llX", index,
				static_cast<unsigned long long>(frame.AddrPC.Offset), symbol->Name,
				static_cast<unsigned long long>(displacement));
		} else {
			WriteLine(file, "  #%02lu 0x%016llX", index,
				static_cast<unsigned long long>(frame.AddrPC.Offset));
		}
	}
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
		WriteLine(file, "[%04u-%02u-%02u %02u:%02u:%02u.%03u] First-chance access violation; thread=%lu; code=0x%08lX; address=0x%016llX",
			time.wYear, time.wMonth, time.wDay, time.wHour, time.wMinute,
			time.wSecond, time.wMilliseconds,
			GetCurrentThreadId(), record->ExceptionCode,
			static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(record->ExceptionAddress)));
		if (record->NumberParameters >= 2) {
			const char* operation = record->ExceptionInformation[0] == 0 ? "read" :
				record->ExceptionInformation[0] == 1 ? "write" :
				record->ExceptionInformation[0] == 8 ? "execute" : "unknown";
			WriteLine(file, "  operation=%s; target=0x%016llX", operation,
				static_cast<unsigned long long>(record->ExceptionInformation[1]));
		}
		WriteStack(file, exception);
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

	return SUCCEEDED(StringCchPrintfW(g_logPath, _countof(g_logPath),
		L"%s\\ScreenStream-crash.log", directory));
}
}

bool ExceptionLogger::Install() {
	if (!SetLogPath()) return false;

	HANDLE process = GetCurrentProcess();
	SymSetOptions(SYMOPT_DEFERRED_LOADS | SYMOPT_UNDNAME);
	if (!SymInitialize(process, nullptr, TRUE) && GetLastError() != ERROR_INVALID_PARAMETER)
		return false;

	if (!AddVectoredExceptionHandler(1, OnFirstChanceException))
		return false;
	return true;
}
