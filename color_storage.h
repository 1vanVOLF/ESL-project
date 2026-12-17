#ifndef COLOR_STORAGE_H
#define COLOR_STORAGE_H

#include <stdint.h>
#include <stdbool.h>
#include "hsv_color.h"

#define COLOR_STORAGE_BOOTLOADER_ADDR   0xE0000UL
#define COLOR_STORAGE_PAGE_SIZE         0x1000UL   /* 4096 bytes */
#define COLOR_STORAGE_PAGE_COUNT        3U
#define COLOR_STORAGE_AREA_SIZE         (COLOR_STORAGE_PAGE_SIZE * COLOR_STORAGE_PAGE_COUNT)
#define COLOR_STORAGE_START_ADDR        (COLOR_STORAGE_BOOTLOADER_ADDR - COLOR_STORAGE_AREA_SIZE)
#define COLOR_STORAGE_END_ADDR          (COLOR_STORAGE_START_ADDR + COLOR_STORAGE_AREA_SIZE)

#define COLOR_STORAGE_NAMED_COLOR_MAX   10U
#define COLOR_STORAGE_NAME_MAX_LENGTH  15U

typedef struct
{
    char  name[COLOR_STORAGE_NAME_MAX_LENGTH + 1U];
    hsv_t color;
} color_storage_named_color_t;

bool color_storage_load(hsv_t *p_hsv);

void color_storage_save(hsv_t hsv);

bool color_storage_named_get(const char *name, hsv_t *p_hsv);
bool color_storage_named_set(const char *name, hsv_t hsv);
bool color_storage_named_delete(const char *name);
uint32_t color_storage_named_count(void);
bool color_storage_named_get_at(uint32_t index, color_storage_named_color_t *p_color);

#endif
