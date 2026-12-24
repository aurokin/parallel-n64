// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <fstream>
#include <string>
#include <vector>

// Files named by UTF-8 paths, which is what a libretro frontend hands to a core
// on every system. Windows' own char functions read a path in the system's code
// page instead, so there "C:\Users\Jürgen" names a folder that does not exist.
// Open player files through these functions, never by std::string directly.
// Everywhere but on Windows they are the plain calls.
namespace RDP
{
namespace utf8
{
struct FileInfo
{
	enum class Kind { File, Directory, Other };
	Kind kind = Kind::Other;
	uint64_t size = 0;
	// Seconds since 1970.
	int64_t modified = 0;
};

// Both open in binary mode; test the stream as usual. errno is set on failure.
std::ifstream open_input(const std::string &path);
std::ofstream open_output(const std::string &path);

// False when nothing is there.
bool file_info(const std::string &path, FileInfo &info);
bool is_file(const std::string &path);
bool is_directory(const std::string &path);

// Appends the names in a directory, without "." and "..", in no fixed order.
// False when `path` is not a readable directory.
bool list_directory(const std::string &path, std::vector<std::string> &names);

// One level, like mkdir().
bool make_directory(const std::string &path);
// Takes the place of an existing file, on Windows too.
bool rename_file(const std::string &from, const std::string &to);
bool remove_file(const std::string &path);
// What this process may still write on the disk that holds an existing file or
// directory. False when the system does not say.
bool free_space(const std::string &path, uint64_t &bytes);
}
}
