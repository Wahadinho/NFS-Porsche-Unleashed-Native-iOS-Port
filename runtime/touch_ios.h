#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <SDL3/SDL.h>
void ios_send_scancode(SDL_Scancode sc, bool down);
bool touch_ios_handle_event(const SDL_Event *e, int win_w, int win_h,
                            void (*mouse_pos_fn)(float, float),
                            void (*mouse_btn_fn)(bool, float, float));
const uint8_t *touch_ios_overlay(int ww, int wh, int *tex_w, int *tex_h);
