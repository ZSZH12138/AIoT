// Compile the unchanged production backlight. MSVC flags its pre-existing
// RestoreBrightness int->uint8_t conversion (line 43); GCC target builds accept
// it. Suppress only that conversion warning in this imported translation unit.
// The motor and all test code remain /W4 /WX without this suppression.
#pragma warning(push)
#pragma warning(disable : 4244)
#include "backlight.cc"
#pragma warning(pop)
