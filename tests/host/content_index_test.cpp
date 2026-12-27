// Runs src/platform/content_index.cpp on the PC over folders made here: what it knows must be what the disk has.
// usage: c++ -std=c++20 -Isrc/platform tests/host/content_index_test.cpp src/platform/content_index.cpp -o T && T FOLDER
#include <cstdio>
#include <filesystem>
#include <fstream>

#include "content_index.h"

static int g_failed;
static void check(const char *what, bool good)
{
	if (!good)
		g_failed++, printf("FAIL: %s\n", what);
}

int main(int count, char **arguments)
{
	if (count < 2)
		return 2;
	const std::string root = std::string(arguments[1]) + "/content";
	std::filesystem::remove_all(root);
	std::filesystem::create_directories(root + "/Common/actor");
	std::ofstream(root + "/Common/actor/Mario.szs") << "12345";
	std::ofstream(root + "/top.bin") << "1";
	struct stat about;
	check("a file", content_find(root, root + "/Common/actor/Mario.szs", &about) == CONTENT_THERE && about.st_size == 5 && !S_ISDIR(about.st_mode));
	check("at the top", content_find(root, root + "/top.bin", &about) == CONTENT_THERE && about.st_size == 1);
	check("a folder", content_find(root, root + "/Common/actor", &about) == CONTENT_THERE && S_ISDIR(about.st_mode));
	check("none", content_find(root, root + "/Common/actor/Luigi.szs", &about) == CONTENT_MISSING);
	check("no folder", content_find(root, root + "/EU/actor/Luigi.szs", nullptr) == CONTENT_MISSING);
	// From memory: the disk isn't asked again.
	std::filesystem::remove_all(root);
	check("kept", content_find(root, root + "/Common/actor/Mario.szs", &about) == CONTENT_THERE && about.st_size == 5);
	check("other case", content_find(root, root + "/Common/actor/mario.SZS", nullptr) == CONTENT_THERE);
	for (const char *const other : { "", "/", "/Common/", "/Common/../top.bin", "/Common/..", "//top.bin", "s/top.bin" })
		check(other, content_find(root, root + other, &about) == CONTENT_UNKNOWN);
	check("elsewhere", content_find(root, "save:/user/a.dat", &about) == CONTENT_UNKNOWN);
	printf("%s\n", g_failed ? "FAIL" : "PASS");
	return g_failed != 0;
}
