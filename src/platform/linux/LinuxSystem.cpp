#include "platform/PlatformSystem.hpp"

#include <unistd.h>

namespace neurus::platform
{

std::tm LocalTime(std::time_t time)
{
	std::tm result{};
	// localtime_r writes into the caller's buffer; there is no shared static.
	localtime_r(&time, &result);
	return result;
}

bool IsTerminal(std::FILE* stream)
{
	return stream != nullptr && ::isatty(::fileno(stream)) != 0;
}

bool WriteUtf8(std::FILE* stream, std::string_view text)
{
	return stream != nullptr
		&& (text.empty() || std::fwrite(text.data(), 1, text.size(), stream) == text.size())
		&& std::fflush(stream) == 0;
}

bool BundleProvidesAppIcon()
{
	// No app bundle exists on Linux, so the runtime window icon is the only
	// icon the window system can show.
	return false;
}

} // namespace neurus::platform
