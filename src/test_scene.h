#ifndef X360_TEST_SCENE_H
#define X360_TEST_SCENE_H

#include <stdbool.h>

#include "render/d3d9_device.h"

// Generated shapes through the whole renderer: a textured background, tinted by whether the checks passed, and a
// see-through square the left stick moves, lit while A is held. Runs until Back.
bool test_scene_run(D3D9Device *device, bool passed);

#endif
