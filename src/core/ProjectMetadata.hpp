#pragma once

#include <cstddef>
#include <string>
#include <string_view>

namespace neurus::metadata
{

inline bool ValidExportId(std::string_view id)
{
	if (id.empty() || !((id.front() >= 'a' && id.front() <= 'z') ||
	                    (id.front() >= 'A' && id.front() <= 'Z')))
		return false;
	for (const unsigned char character : id)
		if (!((character >= 'a' && character <= 'z') ||
		      (character >= 'A' && character <= 'Z') ||
		      (character >= '0' && character <= '9') || character == '_'))
			return false;
	return true;
}

inline std::string FoldAscii(std::string value)
{
	for (char& character : value)
		if (character >= 'A' && character <= 'Z')
			character = static_cast<char>(character - 'A' + 'a');
	return value;
}

inline bool ValidResourceBodyShape(std::size_t fields, bool hasData, bool hasExternal)
{
	return fields == 3 && hasData != hasExternal;
}

} // namespace neurus::metadata
