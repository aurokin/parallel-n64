#ifndef PARALLEL_RDP_HIRES_DUMP_WRITER_HPP
#define PARALLEL_RDP_HIRES_DUMP_WRITER_HPP

// The frontend's half of the hi-res texture dump (ADR-0038). The renderer
// offers decoded, named textures (parallel-rdp/rdp_hires_dump.hpp); this
// writer encodes them as PNG and writes them on its own thread, so the
// rendering thread only copies pixels into a bounded queue.
//
// It never overwrites: a file already present (an earlier session's dump, or
// one the author is editing) is left alone. Directories are created on the
// first write, so an enabled dump that meets no texture creates nothing.

#include "parallel-rdp/parallel-rdp/rdp_hires_dump.hpp"
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <vector>
#include <zlib.h>
#ifdef _WIN32
#include <direct.h>
#endif

namespace RDP
{
namespace detail
{
inline void png_put32(std::vector<uint8_t> &out, uint32_t value)
{
	for (int shift = 24; shift >= 0; shift -= 8)
		out.push_back(uint8_t(value >> shift));
}

inline void png_chunk(std::vector<uint8_t> &out, const char *type, const uint8_t *data, size_t size)
{
	png_put32(out, uint32_t(size));
	const size_t start = out.size();
	out.insert(out.end(), type, type + 4);
	out.insert(out.end(), data, data + size);
	png_put32(out, uint32_t(crc32(0, out.data() + start, uInt(out.size() - start))));
}

// An 8-bit RGBA PNG, every row with filter type 0. Empty on failure.
inline std::vector<uint8_t> encode_png_rgba8(uint32_t width, uint32_t height, const std::vector<uint8_t> &rgba8)
{
	const size_t row_bytes = size_t(width) * 4;
	if (!width || !height || rgba8.size() != row_bytes * height)
		return {};
	std::vector<uint8_t> raw;
	raw.reserve((row_bytes + 1) * height);
	for (uint32_t y = 0; y < height; y++)
	{
		raw.push_back(0);
		raw.insert(raw.end(), rgba8.begin() + y * row_bytes, rgba8.begin() + (y + 1) * row_bytes);
	}
	uLongf packed_size = compressBound(uLong(raw.size()));
	std::vector<uint8_t> packed(packed_size);
	if (compress2(packed.data(), &packed_size, raw.data(), uLong(raw.size()), 6) != Z_OK)
		return {};

	static const uint8_t signature[8] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n' };
	std::vector<uint8_t> png(signature, signature + 8);
	std::vector<uint8_t> header;
	png_put32(header, width);
	png_put32(header, height);
	header.insert(header.end(), { 8, 6, 0, 0, 0 }); // 8-bit RGBA, deflate, no interlace
	png_chunk(png, "IHDR", header.data(), header.size());
	png_chunk(png, "IDAT", packed.data(), packed_size);
	png_chunk(png, "IEND", nullptr, 0);
	return png;
}

inline bool hires_dump_path_exists(const std::string &path)
{
	struct stat info;
	return stat(path.c_str(), &info) == 0;
}

inline bool hires_dump_is_directory(const std::string &path)
{
	struct stat info;
	return stat(path.c_str(), &info) == 0 && S_ISDIR(info.st_mode);
}

// mkdir -p. True when the directory exists afterwards.
inline bool hires_dump_make_directories(const std::string &path)
{
	for (size_t i = 1; i <= path.size(); i++)
	{
		if (i < path.size() && path[i] != '/' && path[i] != '\\')
			continue;
		const std::string prefix = path.substr(0, i);
		if (hires_dump_is_directory(prefix))
			continue;
#ifdef _WIN32
		_mkdir(prefix.c_str());
#else
		mkdir(prefix.c_str(), 0777);
#endif
	}
	return hires_dump_is_directory(path);
}
}

class HiresDumpWriter final : public HiresDumpSink
{
public:
	struct Stats
	{
		uint64_t written = 0;
		// Left alone because the file was already there.
		uint64_t existing = 0;
		uint64_t failed = 0;
	};

	// Files go directly into `directory`, named with `ident` as their ROM
	// name. At most `max_pending_bytes` of pixels wait in the queue; past that
	// submit() refuses and the renderer offers the texture again later.
	HiresDumpWriter(std::string directory_, std::string ident_, size_t max_pending_bytes_ = size_t(32) << 20)
		: dir(std::move(directory_)), ident(std::move(ident_)), max_pending_bytes(max_pending_bytes_),
		  worker([this]() { run(); })
	{
	}

	// Writes everything already accepted, then stops.
	~HiresDumpWriter() override
	{
		{
			std::lock_guard<std::mutex> hold(lock);
			stopping = true;
		}
		wake.notify_all();
		worker.join();
	}

	bool submit(HiresDumpTexture &texture) override
	{
		const size_t bytes = texture.rgba8.size();
		{
			std::lock_guard<std::mutex> hold(lock);
			if (stopping || (pending_bytes && pending_bytes + bytes > max_pending_bytes))
				return false;
			pending_bytes += bytes;
			queue.push_back(std::move(texture));
		}
		wake.notify_one();
		return true;
	}

	// Waits until every accepted texture has been written or skipped.
	void wait_idle()
	{
		std::unique_lock<std::mutex> hold(lock);
		idle.wait(hold, [this]() { return queue.empty() && !busy; });
	}

	Stats stats() const
	{
		std::lock_guard<std::mutex> hold(lock);
		return counts;
	}

	const std::string &directory() const { return dir; }

private:
	void run()
	{
		std::unique_lock<std::mutex> hold(lock);
		for (;;)
		{
			wake.wait(hold, [this]() { return stopping || !queue.empty(); });
			if (queue.empty())
				return;
			HiresDumpTexture texture = std::move(queue.front());
			queue.pop_front();
			busy = true;
			hold.unlock();
			const int outcome = write(texture);
			hold.lock();
			pending_bytes -= texture.rgba8.size();
			busy = false;
			(outcome > 0 ? counts.written : outcome == 0 ? counts.existing : counts.failed)++;
			if (queue.empty())
				idle.notify_all();
		}
	}

	// 1 written, 0 already present, -1 failed.
	int write(const HiresDumpTexture &texture)
	{
		const std::string name = detail::hires_dump_file_name(ident, texture.checksum64, texture.formatsize);
		if (name.empty())
			return -1;
		const std::string path = dir + "/" + name;
		if (detail::hires_dump_path_exists(path))
			return 0;
		if (!directory_ready && !(directory_ready = detail::hires_dump_make_directories(dir)))
			return -1;
		const auto png = detail::encode_png_rgba8(texture.width, texture.height, texture.rgba8);
		if (png.empty())
			return -1;
		// Written beside its final name and renamed, so a reader never sees a
		// partial PNG under a key's name.
		const std::string temporary = path + ".part";
		FILE *file = fopen(temporary.c_str(), "wb");
		if (!file)
			return -1;
		const bool ok = fwrite(png.data(), 1, png.size(), file) == png.size();
		if (fclose(file) != 0 || !ok || rename(temporary.c_str(), path.c_str()) != 0)
		{
			remove(temporary.c_str());
			return -1;
		}
		return 1;
	}

	const std::string dir;
	const std::string ident;
	const size_t max_pending_bytes;
	mutable std::mutex lock;
	std::condition_variable wake, idle;
	std::deque<HiresDumpTexture> queue;
	size_t pending_bytes = 0;
	bool stopping = false;
	bool busy = false;
	bool directory_ready = false;
	Stats counts;
	// Declared last: it starts in the constructor and reads everything above.
	std::thread worker;
};
}

#endif
