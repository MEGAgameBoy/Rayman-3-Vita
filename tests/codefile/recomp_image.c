/* made-up test tree, see README.md */
#include "gekko.h"

const uint32_t gk_image_entry = 0x80003100u;
const uint32_t gk_image_bss_addr = 0x80004000u;
const uint32_t gk_image_bss_size = 0x100u;
const char gk_image_sha1[] = "0000000000000000000000000000000000000000";
const uint32_t gk_rel_count = 1;
const gk_rel_entry gk_rel_table[] = {
    {0x1u, 0x100u, 0x12345678u, 0x81700000u, 0x81701000u, 0x100u, "test.rel"},
};
