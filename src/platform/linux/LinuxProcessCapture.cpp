#include "platform/PlatformProcess.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <stdexcept>
#include <system_error>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

namespace neurus
{
namespace
{
class Pipe
{
public:
	Pipe()
	{
		if (::pipe(m_fds.data()) != 0) throw std::system_error(errno, std::generic_category(), "Cannot create pipe");
		for (int fd : m_fds)
		{
			if (::fcntl(fd, F_SETFD, FD_CLOEXEC) == -1)
			{
				const int error = errno;
				::close(m_fds[0]); ::close(m_fds[1]);
				throw std::system_error(error, std::generic_category(), "Cannot protect pipe");
			}
		}
		if (::fcntl(m_fds[0], F_SETFL, O_NONBLOCK) == -1)
		{
			const int error = errno;
			::close(m_fds[0]); ::close(m_fds[1]);
			throw std::system_error(error, std::generic_category(), "Cannot configure pipe");
		}
	}
	~Pipe() { for (int fd : m_fds) if (fd >= 0) ::close(fd); }
	Pipe(const Pipe&) = delete;
	Pipe& operator=(const Pipe&) = delete;
	int Read() const { return m_fds[0]; }
	int Write() const { return m_fds[1]; }
	void CloseWrite() { ::close(m_fds[1]); m_fds[1] = -1; }
private:
	std::array<int, 2> m_fds{-1, -1};
};

void check(int error, const char* message)
{
	if (error != 0) throw std::system_error(error, std::generic_category(), message);
}

void drain(int fd, std::string& destination, std::size_t limit)
{
	std::array<char, 8192> buffer{};
	for (int batch = 0; batch < 32; ++batch)
	{
		const auto count = ::read(fd, buffer.data(), buffer.size());
		if (count < 0 && errno == EINTR) continue;
		if (count <= 0) break;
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
	std::vector<std::string> storage{executable.string()};
	storage.insert(storage.end(), arguments.begin(), arguments.end());
	std::vector<char*> argv;
	for (auto& arg : storage)
	{
		if (arg.find('\0') != std::string::npos) throw std::invalid_argument("Process argument contains NUL");
		argv.push_back(arg.data());
	}
	argv.push_back(nullptr);
	posix_spawn_file_actions_t actions;
	check(posix_spawn_file_actions_init(&actions), "Cannot prepare process files");
	struct ActionsCleanup { posix_spawn_file_actions_t* value; ~ActionsCleanup() { posix_spawn_file_actions_destroy(value); } } cleanup{&actions};
	check(posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0), "Cannot set process input");
	check(posix_spawn_file_actions_adddup2(&actions, out.Write(), STDOUT_FILENO), "Cannot set process output");
	check(posix_spawn_file_actions_adddup2(&actions, err.Write(), STDERR_FILENO), "Cannot set process errors");
	posix_spawnattr_t attributes;
	check(posix_spawnattr_init(&attributes), "Cannot prepare process attributes");
	struct AttributesCleanup { posix_spawnattr_t* value; ~AttributesCleanup() { posix_spawnattr_destroy(value); } } attrCleanup{&attributes};
	check(posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETPGROUP), "Cannot set process group");
	check(posix_spawnattr_setpgroup(&attributes, 0), "Cannot set process group");
	pid_t child = 0;
	check(posix_spawn(&child, executable.c_str(), &actions, &attributes, argv.data(), environ), "Cannot launch process");
	out.CloseWrite(); err.CloseWrite();
	// Never leave descendants from a helper alive when its invocation ends.
	struct ChildCleanup
	{
		pid_t pid;
		bool reaped = false;
		~ChildCleanup()
		{
			::kill(-pid, SIGKILL);
			if (!reaped) { int status; while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {} }
		}
	} childCleanup{child};
	ProcessResult result;
	const auto deadline = std::chrono::steady_clock::now() + timeout;
	int status = 0;
	for (;;)
	{
		drain(out.Read(), result.output, maxOutputBytes);
		drain(err.Read(), result.error, maxOutputBytes);
		const pid_t waited = ::waitpid(child, &status, WNOHANG);
		if (waited == child) { childCleanup.reaped = true; break; }
		if (waited < 0 && errno != EINTR) check(errno, "Cannot wait for process");
		if (std::chrono::steady_clock::now() >= deadline)
		{
			result.timedOut = true;
			::kill(-child, SIGKILL);
			while (::waitpid(child, &status, 0) < 0 && errno == EINTR) {}
			childCleanup.reaped = true;
			break;
		}
		pollfd fds[] = {{out.Read(), POLLIN, 0}, {err.Read(), POLLIN, 0}};
		::poll(fds, 2, 10);
	}
	drain(out.Read(), result.output, maxOutputBytes);
	drain(err.Read(), result.error, maxOutputBytes);
	result.exitCode = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + (WIFSIGNALED(status) ? WTERMSIG(status) : 0);
	return result;
}
}
