#include "platform/PlatformProcess.hpp"

#include <algorithm>
#include <array>
#include <stdexcept>
#include <system_error>
#include <thread>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

namespace neurus
{
namespace
{
class Handle
{
public:
	explicit Handle(HANDLE value = nullptr) : m_value(value) {}
	~Handle() { if (m_value && m_value != INVALID_HANDLE_VALUE) CloseHandle(m_value); }
	Handle(const Handle&) = delete;
	Handle& operator=(const Handle&) = delete;
	HANDLE Get() const { return m_value; }
	void Close() { if (m_value && m_value != INVALID_HANDLE_VALUE) CloseHandle(m_value); m_value = nullptr; }
private:
	HANDLE m_value;
};

void fail(const char* message)
{
	throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), message);
}

std::wstring widen(const std::string& value)
{
	if (value.find('\0') != std::string::npos) throw std::invalid_argument("Process argument contains NUL");
	if (value.empty()) return {};
	const int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
	                                   static_cast<int>(value.size()), nullptr, 0);
	if (!size) fail("Invalid UTF-8 process argument");
	std::wstring result(size, L'\0');
	MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), result.data(), size);
	return result;
}

std::wstring quote(const std::wstring& value)
{
	std::wstring result = L"\"";
	std::size_t slashes = 0;
	for (wchar_t c : value)
	{
		if (c == L'\\') { ++slashes; continue; }
		result.append(slashes * (c == L'"' ? 2 : 1) + (c == L'"' ? 1 : 0), L'\\');
		slashes = 0;
		result.push_back(c);
	}
	result.append(slashes * 2, L'\\');
	return result + L'"';
}

class Pipe
{
public:
	Pipe() : Pipe(create()) {}
	Handle read;
	Handle write;
private:
	static std::array<HANDLE, 2> create()
	{
		std::array<HANDLE, 2> handles{};
		SECURITY_ATTRIBUTES security{sizeof(security), nullptr, TRUE};
		if (!CreatePipe(&handles[0], &handles[1], &security, 0)) fail("Cannot create process pipe");
		if (!SetHandleInformation(handles[0], HANDLE_FLAG_INHERIT, 0))
		{
			CloseHandle(handles[0]); CloseHandle(handles[1]); fail("Cannot protect process pipe");
		}
		return handles;
	}
	explicit Pipe(std::array<HANDLE, 2> handles) : read(handles[0]), write(handles[1]) {}
};

void drain(HANDLE pipe, std::string& destination, std::size_t limit)
{
	std::array<char, 8192> buffer{};
	DWORD available = 0;
	// Bound each drain so a continuously writing child cannot starve the timeout.
	for (int batch = 0; batch < 32 && PeekNamedPipe(pipe, nullptr, 0, nullptr, &available, nullptr) && available; ++batch)
	{
		DWORD count = 0;
		if (!ReadFile(pipe, buffer.data(), std::min<DWORD>(available, static_cast<DWORD>(buffer.size())), &count, nullptr)) break;
		destination.append(buffer.data(), std::min<std::size_t>(count, limit - destination.size()));
	}
}
}

ProcessResult RunCapturedProcess(const std::filesystem::path& executable,
                                const std::vector<std::string>& arguments,
                                std::chrono::milliseconds timeout, std::size_t maxOutputBytes)
{
	if (timeout.count() <= 0) throw std::invalid_argument("Process timeout must be positive");
	Pipe out, err;
	SECURITY_ATTRIBUTES security{sizeof(security), nullptr, TRUE};
	Handle input(CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
	                         &security, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
	if (input.Get() == INVALID_HANDLE_VALUE) fail("Cannot open process input");
	Handle job(CreateJobObjectW(nullptr, nullptr));
	if (!job.Get()) fail("Cannot create process job");
	JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
	limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
	if (!SetInformationJobObject(job.Get(), JobObjectExtendedLimitInformation, &limits, sizeof(limits)))
		fail("Cannot configure process job");

	SIZE_T size = 0;
	InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
	std::vector<unsigned char> storage(size);
	auto* attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
	if (!InitializeProcThreadAttributeList(attributes, 1, 0, &size)) fail("Cannot prepare process attributes");
	struct AttributeCleanup { LPPROC_THREAD_ATTRIBUTE_LIST value; ~AttributeCleanup() { DeleteProcThreadAttributeList(value); } } cleanup{attributes};
	HANDLE inherited[] = {out.write.Get(), err.write.Get(), input.Get()};
	if (!UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
	                               inherited, sizeof(inherited), nullptr, nullptr)) fail("Cannot restrict process handles");
	STARTUPINFOEXW startup{};
	startup.StartupInfo.cb = sizeof(startup);
	startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
	startup.StartupInfo.hStdInput = input.Get();
	startup.StartupInfo.hStdOutput = out.write.Get();
	startup.StartupInfo.hStdError = err.write.Get();
	startup.lpAttributeList = attributes;
	std::wstring command = quote(executable.wstring());
	for (const auto& arg : arguments) command += L" " + quote(widen(arg));
	PROCESS_INFORMATION process{};
	if (!CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, TRUE,
	                    EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW | CREATE_SUSPENDED,
	                    nullptr, nullptr, &startup.StartupInfo, &process)) fail("Cannot launch process");
	Handle child(process.hProcess), thread(process.hThread);
	if (!AssignProcessToJobObject(job.Get(), child.Get()))
	{
		TerminateProcess(child.Get(), 1); fail("Cannot contain process job");
	}
	if (ResumeThread(thread.Get()) == static_cast<DWORD>(-1)) fail("Cannot start process");
	out.write.Close(); err.write.Close(); input.Close();
	ProcessResult result;
	const auto deadline = std::chrono::steady_clock::now() + timeout;
	for (;;)
	{
		drain(out.read.Get(), result.output, maxOutputBytes);
		drain(err.read.Get(), result.error, maxOutputBytes);
		const DWORD state = WaitForSingleObject(child.Get(), 0);
		if (state == WAIT_OBJECT_0) break;
		if (state == WAIT_FAILED) fail("Cannot wait for process");
		if (std::chrono::steady_clock::now() >= deadline)
		{
			result.timedOut = true;
			TerminateJobObject(job.Get(), 1);
			WaitForSingleObject(child.Get(), INFINITE);
			break;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	drain(out.read.Get(), result.output, maxOutputBytes);
	drain(err.read.Get(), result.error, maxOutputBytes);
	DWORD code = 0;
	if (!GetExitCodeProcess(child.Get(), &code)) fail("Cannot read process status");
	result.exitCode = static_cast<int>(code);
	return result;
}
}
