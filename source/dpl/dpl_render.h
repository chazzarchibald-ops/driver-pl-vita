/* dpl_render.h - DPL's vitaGL renderer (dpl_render_vgl.c). */
#ifndef DPL_RENDER_H
#define DPL_RENDER_H
#include <stdint.h>
/* Start vitaGL and map guest RAM for the GPU. After the guest arena is allocated (vitaGL takes most of what
 * is left), before the game runs. 0 also when rendering is switched off (DPL_RENDER=0). */
int dpl_render_init(void *arena, uint32_t bytes);
#endif
