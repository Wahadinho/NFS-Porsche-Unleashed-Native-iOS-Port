/* Keyboard state shared by USER32 and DirectInput, updated on the host main thread. */
#pragma once
#include <SDL3/SDL.h>
#include <stdint.h>

extern volatile uint8_t vk_down[256];     /* Windows virtual-key codes */
extern volatile uint8_t dik_down[256];    /* DirectInput key codes (PC set 1 scancodes, 0x80 bit = extended) */

typedef struct KeyMap { uint8_t vk, dik; } KeyMap;
KeyMap key_map(SDL_Scancode s);

/* mouse, in game client coordinates; relative motion accumulates for DirectInput */
extern volatile int mouse_x, mouse_y, mouse_dx, mouse_dy, mouse_dz;
extern volatile uint8_t mouse_btn[3];

/* buffered keyboard events for DirectInput GetDeviceData */
typedef struct KeyEv { uint8_t dik, down; uint32_t time, seq; } KeyEv;
#define KEYEV_N 256
extern KeyEv keyev[KEYEV_N];
extern volatile uint32_t keyev_count;   /* total pushed; ring index = count % KEYEV_N */
void keyev_push(uint8_t dik, bool down);

/* game controllers (opened on the host main thread on hotplug) */
#define MAX_PADS 4
extern SDL_Gamepad *volatile pads[MAX_PADS];
