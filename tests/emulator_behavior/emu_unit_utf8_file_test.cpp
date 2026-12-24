// SPDX-License-Identifier: MIT
// utf8_file.hpp: files under UTF-8 paths. On Linux these are the plain calls;
// the test earns its keep when it is built for Windows and run there, where the
// system's own char functions would not find these folders.
#include "mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp/utf8_file.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <ctime>
#include <iostream>
#include <iterator>
#ifndef _WIN32
#include <unistd.h>
#endif

using namespace RDP::utf8;

static void check(bool condition, const std::string &message)
{
	if (!condition)
	{
		std::cerr << "FAIL: " << message << '\n';
		std::exit(1);
	}
}

static void write(const std::string &path, const std::string &text)
{
	std::ofstream file = open_output(path);
	file << text;
	file.close();
	check(bool(file), "write " + path);
}

static std::string read(const std::string &path)
{
	std::ifstream file = open_input(path);
	check(bool(file), "open " + path);
	return std::string(std::istreambuf_iterator<char>(file), {});
}

static void test_folder(const std::string &folder)
{
	FileInfo info;
	check(!file_info(folder, info) && !is_directory(folder), folder + " is not there yet");
	check(make_directory(folder) && is_directory(folder) && !is_file(folder), "make " + folder);

	const std::string first = folder + "/Pok\xc3\xa9mon \xe3\x82\xbc.phrb", second = folder + "/b.phrb";
	write(first, "line\nline\r\n\x1a""end");
	check(read(first) == "line\nline\r\n\x1a""end", "bytes come back unchanged");
	check(file_info(first, info) && info.kind == FileInfo::Kind::File && info.size == 15, "size");
	check(std::llabs((long long)info.modified - (long long)std::time(nullptr)) < 3600, "time in seconds since 1970");

	check(make_directory(folder + "/sub"), "a subfolder");
	write(second, "old");
	std::vector<std::string> names;
	check(list_directory(folder, names), "list " + folder);
	std::sort(names.begin(), names.end());
	check(names == std::vector<std::string>{ "Pok\xc3\xa9mon \xe3\x82\xbc.phrb", "b.phrb", "sub" }, "names in UTF-8");

	check(rename_file(first, second), "rename over an existing file");
	check(!is_file(first) && read(second).size() == 15, "the new file took its place");

	names.clear();
	check(!list_directory(second, names) && !list_directory(folder + "/none", names) && names.empty(),
	      "a file or a missing folder is not listed");
	errno = 0;
	check(!open_input(folder + "/none") && errno == ENOENT, "a missing file sets errno");
	uint64_t space = 0;
	check(free_space(folder, space) && space > 0 && free_space(second, space) && space > 0 &&
	      !free_space(folder + "/none", space), "free space, of a folder and of a file in it");
	check(remove_file(second) && !is_file(second), "remove");
}

// Packs reach tens of gigabytes, so offsets must not stop at 2 or 4 GB.
static const uint64_t FAR = uint64_t(5) << 30;

static void read_far(const std::string &path)
{
	FileInfo info;
	check(file_info(path, info) && info.size == FAR + 8, "the size of a file over 4 GB");
	std::ifstream file = open_input(path);
	char bytes[8] = {};
	file.seekg(std::streamoff(FAR), std::ios::beg);
	file.read(bytes, 8);
	check(bool(file) && std::string(bytes, 8) == "far away", "read past 4 GB");
	file.seekg(0, std::ios::end);
	check(uint64_t(std::streamoff(file.tellg())) == FAR + 8, "tell past 4 GB");
}

// usage: test [FOLDER [FILE]]: an empty folder to work in, by default a temporary
// one; a file made beforehand with "far away" 5 GB in (Windows needs its own tool
// to make a sparse one).
int main(int argc, char **argv)
{
	std::string root = argc > 1 ? argv[1] : "";
#ifndef _WIN32
	char temporary[] = "/tmp/utf8_file_XXXXXX";
	if (root.empty() && mkdtemp(temporary))
		root = temporary;
#endif
	check(!root.empty(), "a folder to work in");
	for (const char *name : { "plain", "My Games", "J\xc3\xbcrgen M\xc3\xbcller", "\xc5\x81\xc3\xb3""d\xc5\xba",
	                          "\xe3\x82\xbc\xe3\x83\xab\xe3\x83\x80\xe3\x81\xae\xe4\xbc\x9d\xe8\xaa\xac" })
	{
		const std::string folder = root + "/" + name;
		test_folder(folder);
#ifndef _WIN32
		check(rmdir((folder + "/sub").c_str()) == 0 && rmdir(folder.c_str()) == 0, "nothing else was left in " + folder);
#endif
	}
	if (argc > 2)
		read_far(argv[2]);
	else
	{
		const std::string path = root + "/far";
		std::ofstream file = open_output(path);
		file.seekp(std::streamoff(FAR));
		file << "far away";
		file.close();
		check(bool(file), "write past 4 GB");
		read_far(path);
		check(remove_file(path), "remove the large file");
	}
#ifndef _WIN32
	if (argc < 2)
		rmdir(root.c_str());
#endif
	return 0;
}
