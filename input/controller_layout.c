#include <string.h>

#include "controller_layout.h"
#include "obelisk_input_protocol.h"

static uint32_t bit(unsigned int value) { return 1u << value; }

enum obelisk_input_layout obelisk_input_layout_for_device(
    enum obelisk_input_layout layout, uint16_t vendor) {
  if (layout != OBELISK_INPUT_LAYOUT_AUTO) return layout;
  return vendor == 0x057e ? OBELISK_INPUT_LAYOUT_NINTENDO : OBELISK_INPUT_LAYOUT_XBOX;
}

uint32_t obelisk_input_map_buttons(enum obelisk_input_layout layout, uint32_t buttons) {
  if (layout != OBELISK_INPUT_LAYOUT_NINTENDO) return buttons;

  uint32_t mapped = buttons;
  const uint32_t face_buttons = bit(SI_BUTTON_SOUTH) | bit(SI_BUTTON_EAST) |
                                bit(SI_BUTTON_WEST) | bit(SI_BUTTON_NORTH);
  mapped &= ~face_buttons;
  if (buttons & bit(SI_BUTTON_SOUTH)) mapped |= bit(SI_BUTTON_EAST);
  if (buttons & bit(SI_BUTTON_EAST)) mapped |= bit(SI_BUTTON_SOUTH);
  if (buttons & bit(SI_BUTTON_WEST)) mapped |= bit(SI_BUTTON_NORTH);
  if (buttons & bit(SI_BUTTON_NORTH)) mapped |= bit(SI_BUTTON_WEST);
  return mapped;
}

int obelisk_input_parse_layout(const char *name, enum obelisk_input_layout *layout) {
  if (!strcmp(name, "auto")) *layout = OBELISK_INPUT_LAYOUT_AUTO;
  else if (!strcmp(name, "xbox")) *layout = OBELISK_INPUT_LAYOUT_XBOX;
  else if (!strcmp(name, "nintendo")) *layout = OBELISK_INPUT_LAYOUT_NINTENDO;
  else return 0;
  return 1;
}
