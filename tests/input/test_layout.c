#include <assert.h>
#include <stdint.h>

#include "../../input/obelisk_input_protocol.h"

enum obelisk_input_layout {
  OBELISK_INPUT_LAYOUT_AUTO,
  OBELISK_INPUT_LAYOUT_XBOX,
  OBELISK_INPUT_LAYOUT_NINTENDO,
};

enum obelisk_input_layout obelisk_input_layout_for_device(
    enum obelisk_input_layout layout, uint16_t vendor);
uint32_t obelisk_input_map_buttons(enum obelisk_input_layout layout, uint32_t buttons);

static uint32_t button(unsigned int value) { return 1u << value; }

int main(void) {
  assert(obelisk_input_layout_for_device(OBELISK_INPUT_LAYOUT_AUTO, 0x057e) ==
         OBELISK_INPUT_LAYOUT_NINTENDO);
  assert(obelisk_input_layout_for_device(OBELISK_INPUT_LAYOUT_AUTO, 0x045e) ==
         OBELISK_INPUT_LAYOUT_XBOX);
  assert(obelisk_input_map_buttons(OBELISK_INPUT_LAYOUT_NINTENDO, button(SI_BUTTON_SOUTH)) == button(SI_BUTTON_EAST));
  assert(obelisk_input_map_buttons(OBELISK_INPUT_LAYOUT_NINTENDO, button(SI_BUTTON_EAST)) == button(SI_BUTTON_SOUTH));
  assert(obelisk_input_map_buttons(OBELISK_INPUT_LAYOUT_NINTENDO, button(SI_BUTTON_WEST)) == button(SI_BUTTON_NORTH));
  assert(obelisk_input_map_buttons(OBELISK_INPUT_LAYOUT_NINTENDO, button(SI_BUTTON_NORTH)) == button(SI_BUTTON_WEST));
  return 0;
}
