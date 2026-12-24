// SPDX-License-Identifier: MIT

#include "utf8_file.hpp"

#include <utility>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <wchar.h>
#else
#include <cstdio>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#endif

namespace RDP
{
namespace utf8
{
#ifdef _WIN32
static std::wstring widen(const std::string &text)
{
	if (text.empty())
		return {};
	// Text that is not UTF-8 is read as the system's code page, as a frontend
	// built without Unicode support would pass it. That holds for a whole path:
	// such a folder joined with a listed (UTF-8) name outside ASCII is not found.
	UINT page = CP_UTF8;
	int size = MultiByteToWideChar(page, MB_ERR_INVALID_CHARS, text.data(), int(text.size()), nullptr, 0);
	if (size <= 0)
	{
		page = CP_ACP;
		size = MultiByteToWideChar(page, 0, text.data(), int(text.size()), nullptr, 0);
	}
	std::wstring wide(size_t(size > 0 ? size : 0), L'\0');
	if (size > 0)
		MultiByteToWideChar(page, 0, text.data(), int(text.size()), &wide[0], size);
	return wide;
}

static std::string narrow(const wchar_t *wide)
{
	const int size = WideCharToMultiByte(CP_UTF8, 0, wide, -1, nullptr, 0, nullptr, nullptr);
	if (size <= 1)
		return {};
	std::string text(size_t(size), '\0');
	WideCharToMultiByte(CP_UTF8, 0, wide, -1, &text[0], size, nullptr, nullptr);
	text.resize(size_t(size) - 1);
	return text;
}

std::ifstream open_input(const std::string &path)
{
	return std::ifstream(widen(path).c_str(), std::ios::in | std::ios::binary);
}

std::ofstream open_output(const std::string &path)
{
	return std::ofstream(widen(path).c_str(), std::ios::out | std::ios::binary);
}

bool file_info(const std::string &path, FileInfo &info)
{
	struct __stat64 status;
	if (_wstat64(widen(path).c_str(), &status) != 0)
		return false;
	const auto type = status.st_mode & _S_IFMT;
	info.kind = type == _S_IFDIR ? FileInfo::Kind::Directory :
	            type == _S_IFREG ? FileInfo::Kind::File : FileInfo::Kind::Other;
	info.size = uint64_t(status.st_size);
	info.modified = int64_t(status.st_mtime);
	return true;
}

bool list_directory(const std::string &path, std::vector<std::string> &names)
{
	WIN32_FIND_DATAW found;
	const HANDLE search = FindFirstFileW((widen(path) + L"\\*").c_str(), &found);
	if (search == INVALID_HANDLE_VALUE)
		return false;
	do
	{
		auto name = narrow(found.cFileName);
		if (!name.empty() && name != "." && name != "..")
			names.push_back(std::move(name));
	} while (FindNextFileW(search, &found));
	FindClose(search);
	return true;
}

bool make_directory(const std::string &path)
{
	return CreateDirectoryW(widen(path).c_str(), nullptr) != 0;
}

bool rename_file(const std::string &from, const std::string &to)
{
	return MoveFileExW(widen(from).c_str(), widen(to).c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
}

bool remove_file(const std::string &path)
{
	return DeleteFileW(widen(path).c_str()) != 0;
}

bool free_space(const std::string &path, uint64_t &bytes)
{
	FileInfo info;
	if (!file_info(path, info))
		return false;
	// The system wants a directory.
	const std::string directory =
		info.kind == FileInfo::Kind::Directory ? path : path.substr(0, path.find_last_of("/\\") + 1);
	ULARGE_INTEGER available;
	if (!GetDiskFreeSpaceExW(widen(directory).c_str(), &available, nullptr, nullptr))
		return false;
	bytes = available.QuadPart;
	return true;
}
#else
std::ifstream open_input(const std::string &path)
{
	return std::ifstream(path, std::ios::in | std::ios::binary);
}

std::ofstream open_output(const std::string &path)
{
	return std::ofstream(path, std::ios::out | std::ios::binary);
}

bool file_info(const std::string &path, FileInfo &info)
{
	struct stat status;
	if (stat(path.c_str(), &status) != 0)
		return false;
	info.kind = S_ISDIR(status.st_mode) ? FileInfo::Kind::Directory :
	            S_ISREG(status.st_mode) ? FileInfo::Kind::File : FileInfo::Kind::Other;
	info.size = uint64_t(status.st_size);
	info.modified = int64_t(status.st_mtime);
	return true;
}

bool list_directory(const std::string &path, std::vector<std::string> &names)
{
	DIR *directory = opendir(path.c_str());
	if (!directory)
		return false;
	while (const dirent *entry = readdir(directory))
	{
		std::string name = entry->d_name;
		if (name != "." && name != "..")
			names.push_back(std::move(name));
	}
	closedir(directory);
	return true;
}

bool make_directory(const std::string &path)
{
	return mkdir(path.c_str(), 0777) == 0;
}

bool rename_file(const std::string &from, const std::string &to)
{
	return rename(from.c_str(), to.c_str()) == 0;
}

bool remove_file(const std::string &path)
{
	return remove(path.c_str()) == 0;
}

bool free_space(const std::string &path, uint64_t &bytes)
{
	struct statvfs disk;
	if (statvfs(path.c_str(), &disk) != 0)
		return false;
	bytes = uint64_t(disk.f_bavail) * disk.f_frsize;
	return true;
}
#endif

bool is_file(const std::string &path)
{
	FileInfo info;
	return file_info(path, info) && info.kind == FileInfo::Kind::File;
}

bool is_directory(const std::string &path)
{
	FileInfo info;
	return file_info(path, info) && info.kind == FileInfo::Kind::Directory;
}
}
}
