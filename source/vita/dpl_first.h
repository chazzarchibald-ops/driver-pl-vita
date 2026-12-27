/* dpl_first.h - what a first start on a new Vita needs (port, 12-26, players' wishes passed on by the user): the folders, the prototype's
 * lists, the shaders the game is known to use, a loading screen. Data: dpl_first_data.c (generated). */
#ifndef DPL_FIRST_H
#define DPL_FIRST_H
enum { DPL_FIRST_LISTS = 6, DPL_FIRST_PIC_W = 640, DPL_FIRST_PIC_H = 480 };
typedef struct { const char *name; const unsigned char *data; unsigned size; } dpl_first_list;
extern const dpl_first_list dpl_first_lists[DPL_FIRST_LISTS];
extern const unsigned char dpl_first_pal[768], dpl_first_pic[DPL_FIRST_PIC_W * DPL_FIRST_PIC_H];   /* RGB palette; one byte a pixel */
extern const unsigned dpl_first_nkeys;             /* render program keys (prog_key_t, dpl_render_vgl.c), the most used first */
extern const unsigned dpl_first_keys[][8];

void dpl_first_files(void);                        /* ux0:data/DPLVita/game and proto, the six lists in proto; every start, writes only what is missing */
void dpl_first_seeds(void);                        /* the keys into the GPU layer's seen list (after xgl_seen_load) */
/* vita/dpl_settings.c, the loading screen: percent 0..100; dpl_loading_end gives its picture's memory back (the last frame stays up until the game draws) */
void dpl_loading(int percent);
void dpl_loading_end(void);
int dpl_settings_boot(void);                       /* 0: the player closes the game (no shader compiler) */
#endif
