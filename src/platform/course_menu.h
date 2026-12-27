// Whether a menu is up in a course, as B goes back in it and does something else in play.
#ifndef X360_COURSE_MENU_H
#define X360_COURSE_MENU_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

// The game's menus call it in each step they wait for a choice (tools/memory_patches.py).
void course_menu_waits(void);
bool course_menu_open(void);

#ifdef __cplusplus
}
#endif

#endif
