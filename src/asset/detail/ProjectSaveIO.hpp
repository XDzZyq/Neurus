#pragma once

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

namespace neurus::project
{
class Project;

namespace detail
{
/// Filesystem I/O borrowed for the duration of a single project save.
class ProjectSaveIO
{
public:
	virtual ~ProjectSaveIO() = default;
	virtual std::FILE* CreateOutput(const std::filesystem::path& target);
	virtual void CopyFile(const std::filesystem::path& source, const std::filesystem::path& target,
	                      std::FILE* output);
	virtual void Flush(std::ofstream& stream) { stream.flush(); }
	virtual void Close(std::ofstream& stream) { stream.close(); }
	virtual void Replace(const std::filesystem::path& staged, const std::filesystem::path& document)
	{
		std::filesystem::rename(staged, document);
	}
};

void SaveProjectFile(const Project& project, const std::string& path, ProjectSaveIO& files);
} // namespace detail
} // namespace neurus::project
