// What only the GPU reads of the world map's models, 122 MB of vertices, indices and textures for all nine worlds: kept
// out of the archives, in one file, and read when a draw first needs it. tools/shrink_assets.py takes it out of them.
#ifndef X360_STREAMED_DATA_H
#define X360_STREAMED_DATA_H

enum {
	// The file's bytes have these guest addresses, which are only names: nothing is there. The file is as long as it is.
	X360_STREAMED_BASE = 0x30000000,
	X360_STREAMED_END = 0x40000000,
	// At the end of an archive that had data taken out: the places in it, counted from its start, that name some, as
	// a number of 4 bytes each; how many; and this. A place holds the address, and the game wants it less the place's own.
	X360_STREAMED_MARK = 0x58464958,
	// The file starts with this, a count, and for each world where its vertices and indices begin and end in it.
	X360_STREAMED_GEOMETRY_MARK = 0x5747454F,
	X360_STREAMED_WORLDS_MOST = 16,
};
#define X360_STREAMED_FILE "game:\\game\\content\\Common\\course_select\\worlds.gpu"

#endif
