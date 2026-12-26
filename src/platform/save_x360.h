// The game's saves: a content package on the hard disk, as any 360 game's, since a title may not be able to write beside
// its .xex.
#ifndef X360_SAVE_H
#define X360_SAVE_H

// Mounts the package and has the runtime keep the game's saves there. Without one they go beside the .xex.
void save_open();
// Has what was written reach the disk. The game asks for it after each save.
void save_flush();

#endif
