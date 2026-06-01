#pragma once
#include "hola.hpp"
#include <SDL2/SDL_ttf.h>

typedef struct {
    TTF_Font* sans_regular36;
    TTF_Font* sans_bold36;
    TTF_Font* sans_bold48;

    /* Optional: place NotoSansHebrew-Regular.ttf / Bold.ttf in romfs:/fonts. */
    TTF_Font* sans_hebrew_regular36;
    TTF_Font* sans_hebrew_bold36;
    TTF_Font* sans_hebrew_bold48;
} HolaFontPile;

HolaFontPile hola_get_font_pile();
HolaFontPile* hola_get_font_pile_ref();