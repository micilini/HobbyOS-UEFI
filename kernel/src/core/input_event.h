#ifndef INPUT_EVENT_H
#define INPUT_EVENT_H

#include <stdint.h>

#define KEY_SPECIAL_LEFT      0xF1
#define KEY_SPECIAL_RIGHT     0xF2
#define KEY_SPECIAL_UP        0xF3
#define KEY_SPECIAL_DOWN      0xF4
#define KEY_SPECIAL_PAGE_UP   0xF5
#define KEY_SPECIAL_PAGE_DOWN 0xF6
#define KEY_SPECIAL_HOME      0xF7
#define KEY_SPECIAL_END       0xF8



typedef enum
{
    INPUT_EVENT_CHAR    = 0,
    INPUT_EVENT_SPECIAL = 1
} input_event_type_t;

/* Source identity follows the input, independently of the modal route.
 * PS/2 has one permanent binding. USB slots may be recycled after detach. */
enum {
    INPUT_SOURCE_SYNTHETIC = 0,
    INPUT_SOURCE_PS2,
    INPUT_SOURCE_USB
};

typedef struct
{
    uint8_t type, value;
    uint8_t source, controller, slot;
    uint8_t modifiers, usage, repeated;
    uint64_t generation;
#ifdef HOBBYOS_INPUT_TIMING
    uint64_t timing;
#endif
} input_event_t;

#ifdef HOBBYOS_INPUT_TIMING
_Static_assert(sizeof(input_event_t) == 24, "timed input record layout");
#else
_Static_assert(sizeof(input_event_t) == 16, "input record layout");
#endif

static inline input_event_t input_event_char(char c)
{
    return (input_event_t){.type = INPUT_EVENT_CHAR, .value = (uint8_t)c};
}

static inline input_event_t input_event_special(uint8_t key)
{
    return (input_event_t){.type = INPUT_EVENT_SPECIAL, .value = key};
}

#endif
