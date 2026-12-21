#ifndef OBELISK_INPUT_CONTROLLER_LAYOUT_H
#define OBELISK_INPUT_CONTROLLER_LAYOUT_H

#include <stdint.h>

enum obelisk_input_layout {
  OBELISK_INPUT_LAYOUT_AUTO,
  OBELISK_INPUT_LAYOUT_XBOX,
  OBELISK_INPUT_LAYOUT_NINTENDO,
};

enum obelisk_input_layout obelisk_input_layout_for_device(
    enum obelisk_input_layout layout, uint16_t vendor);
uint32_t obelisk_input_map_buttons(enum obelisk_input_layout layout, uint32_t buttons);
int obelisk_input_parse_layout(const char *name, enum obelisk_input_layout *layout);

#endif
