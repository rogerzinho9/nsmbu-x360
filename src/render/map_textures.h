// The world map's textures, prepared before they are drawn: turning to the view of the whole map from above draws many for
// the first time at once, and reading and making them in that frame stopped the picture for a quarter of a second.
#ifndef X360_MAP_TEXTURES_H
#define X360_MAP_TEXTURES_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// A world's archive is in memory, with this texture (FTEX, a .bfres's) of its model. first: before the others', as the
// castle's is, which the view from above is of.
void map_texture_found(uint32_t texture, bool first);
// The map is being loaded: what its last visit drew first is read from the disk already.
void map_prepare(void);

#ifdef __cplusplus
}

// Between frames, on the render thread: goes on with them while there is memory to spare. One at most while the map is drawn;
// while it is loading, when a frame has nothing else to do, those its last visit began with, for a good part of the frame.
void map_textures_step();
#endif

#endif
