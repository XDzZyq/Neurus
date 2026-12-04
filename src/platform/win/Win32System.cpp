#include "platform/PlatformSystem.hpp"

#include <io.h>
#include <algorithm>
#include <limits>
#include <string>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace neurus::platform
{

std::tm LocalTime(std::time_t time)
{
	std::tm result{};
	// localtime_s writes into the caller's buffer; a failure leaves it zeroed.
	localtime_s(&result, &time);
	return result;
}

bool IsTerminal(std::FILE* stream)
{
	return stream != nullptr && ::_isatty(::_fileno(stream)) != 0;
}

bool WriteUtf8(std::FILE* stream, std::string_view text)
{
	if (stream == nullptr)
		return false;
	if (text.empty())
		return std::fflush(stream) == 0;

	const auto handle = reinterpret_cast<HANDLE>(::_get_osfhandle(::_fileno(stream)));
	DWORD mode = 0;
	if (!GetConsoleMode(handle, &mode))
		return std::fwrite(text.data(), 1, text.size(), stream) == text.size()
			&& std::fflush(stream) == 0;

	// WriteConsoleW bypasses the shared console code page without changing it.
	if (text.size() > static_cast<size_t>(std::numeric_limits<int>::max()))
		return false;
	const int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
		text.data(), static_cast<int>(text.size()), nullptr, 0);
	if (size == 0)
		return false;
	std::wstring wide(size, L'\0');
	if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
		text.data(), static_cast<int>(text.size()), wide.data(), size) != size
		|| std::fflush(stream) != 0)
		return false;

	for (size_t offset = 0; offset < wide.size();)
	{
		const auto count = static_cast<DWORD>(std::min<size_t>(wide.size() - offset, 16384));
		DWORD written = 0;
		if (!WriteConsoleW(handle, wide.data() + offset, count, &written, nullptr) || written == 0)
			return false;
		offset += written;
	}
	return true;
}

bool BundleProvidesAppIcon()
{
	// Explorer and the taskbar read the executable's embedded icon, not a bundle.
	return false;
}

} // namespace neurus::platform
