#include "content_index.h"

#include <cctype>
#include <cerrno>
#include <mutex>
#include <string_view>
#include <unordered_map>

#include <dirent.h>

namespace {

struct Entry {
	uint32_t bytes;
	bool sized, folder;
};

struct Folder {
	bool listed = false, missing = false;
	std::unordered_map<std::string, Entry> entries;
};

std::mutex g_mutex;
std::unordered_map<std::string, Folder> g_folders;

// The disk's names have no case.
std::string lower(std::string_view name)
{
	std::string out(name);
	for (char &letter : out)
		letter = (char)tolower((unsigned char)letter);
	return out;
}

Folder &folder_of(const std::string &path)
{
	const auto [place, added] = g_folders.try_emplace(lower(path));
	Folder &folder = place->second;
	if (!added)
		return folder;
	DIR *const listing = opendir(path.c_str());
	if (!listing) {
		folder.missing = errno == ENOENT;
		return folder;
	}
	errno = 0;
	while (const dirent *const entry = readdir(listing))
		folder.entries.try_emplace(lower(entry->d_name), Entry{});
	folder.listed = !errno;
	closedir(listing);
	return folder;
}

}

ContentKnown content_find(const std::string &root, const std::string &path, struct stat *about)
{
	if (path.size() < root.size() + 2 || path.compare(0, root.size(), root) != 0 || path[root.size()] != '/')
		return CONTENT_UNKNOWN;
	const size_t slash = path.rfind('/');
	const std::string name = path.substr(slash + 1);
	// Names that mean another folder, and paths a folder's name ends.
	if (name.empty() || name == "." || name == ".." || path.find("/../") != std::string::npos || path.find("//") != std::string::npos)
		return CONTENT_UNKNOWN;
	const std::lock_guard<std::mutex> lock(g_mutex);
	Folder &folder = folder_of(path.substr(0, slash));
	if (folder.missing)
		return CONTENT_MISSING;
	if (!folder.listed)
		return CONTENT_UNKNOWN;
	const auto found = folder.entries.find(lower(name));
	if (found == folder.entries.end())
		return CONTENT_MISSING;
	if (!about)
		return CONTENT_THERE;
	Entry &entry = found->second;
	if (!entry.sized) {
		struct stat now;
		if (stat(path.c_str(), &now) != 0)
			return CONTENT_UNKNOWN;
		entry = { (uint32_t)now.st_size, true, S_ISDIR(now.st_mode) != 0 };
	}
	*about = {};
	about->st_mode = entry.folder ? S_IFDIR : S_IFREG;
	about->st_size = (off_t)entry.bytes;
	return CONTENT_THERE;
}
