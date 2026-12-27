// What is in the folders of the game's files, which don't change while it runs. The title asks whether a file is there, and
// how long it is, before it opens it, and for some that aren't; each time was a trip to the disk, with the game's processor
// kept, twice.
#ifndef X360_CONTENT_INDEX_H
#define X360_CONTENT_INDEX_H

#include <string>

#include <sys/stat.h>

enum ContentKnown {
	// Not one of the game's files, or its folder can't be listed: ask the disk.
	CONTENT_UNKNOWN,
	CONTENT_MISSING,
	CONTENT_THERE,
};

// root: the folder of the game's files; path: anything. about, unless null, gets the kind and the size of what is there.
ContentKnown content_find(const std::string &root, const std::string &path, struct stat *about);

#endif
