/* OpenChime GUI -- the keys the application handles, named once.
 *
 * Letters and digits are their ASCII (upper-case) code, as the key is
 * labelled; every other key the application handles has an OCK_ name. SDL's
 * keycodes are mapped here and nowhere else, so a platform whose keyboard
 * differs (the Mac's Command key) changes one function. */
#ifndef OCG_KEYS_H
#define OCG_KEYS_H

#include <SDL3/SDL.h>

enum {
    OCG_KEY_NONE = 0,
    OCG_KEY_SPACE = ' ',
    OCG_KEY_BACK = 0x100, OCG_KEY_TAB, OCG_KEY_RETURN, OCG_KEY_ESCAPE,
    OCG_KEY_SHIFT, OCG_KEY_CONTROL, OCG_KEY_ALT,
    OCG_KEY_PRIOR, OCG_KEY_NEXT, OCG_KEY_END, OCG_KEY_HOME,
    OCG_KEY_LEFT, OCG_KEY_UP, OCG_KEY_RIGHT, OCG_KEY_DOWN,
    OCG_KEY_DELETE, OCG_KEY_APPS,
    OCG_KEY_F1, OCG_KEY_F2, OCG_KEY_F3, OCG_KEY_F4, OCG_KEY_F5, OCG_KEY_F6, OCG_KEY_F7, OCG_KEY_F8, OCG_KEY_F9, OCG_KEY_F10, OCG_KEY_F11, OCG_KEY_F12,
    OCG_KEY_SLASH, OCG_KEY_BACKSLASH, OCG_KEY_COMMA, OCG_KEY_MINUS, OCG_KEY_PLUS
};

static inline int ocg_key_from_sdl(SDL_Keycode k) {
    if (k >= 'a' && k <= 'z') return k - 32;
    if (k >= '0' && k <= '9') return (int)k;
    switch (k) {
    case SDLK_SPACE:     return OCG_KEY_SPACE;
    case SDLK_BACKSPACE: return OCG_KEY_BACK;
    case SDLK_TAB:       return OCG_KEY_TAB;
    case SDLK_RETURN: case SDLK_KP_ENTER: return OCG_KEY_RETURN;
    case SDLK_ESCAPE:    return OCG_KEY_ESCAPE;
    case SDLK_LSHIFT: case SDLK_RSHIFT: return OCG_KEY_SHIFT;
    case SDLK_LCTRL:  case SDLK_RCTRL:  return OCG_KEY_CONTROL;
    case SDLK_LALT:   case SDLK_RALT:   return OCG_KEY_ALT;
    case SDLK_PAGEUP:    return OCG_KEY_PRIOR;
    case SDLK_PAGEDOWN:  return OCG_KEY_NEXT;
    case SDLK_END:       return OCG_KEY_END;
    case SDLK_HOME:      return OCG_KEY_HOME;
    case SDLK_LEFT:      return OCG_KEY_LEFT;
    case SDLK_UP:        return OCG_KEY_UP;
    case SDLK_RIGHT:     return OCG_KEY_RIGHT;
    case SDLK_DOWN:      return OCG_KEY_DOWN;
    case SDLK_DELETE:    return OCG_KEY_DELETE;
    case SDLK_APPLICATION: case SDLK_MENU: return OCG_KEY_APPS;
    case SDLK_F1: return OCG_KEY_F1;   case SDLK_F2: return OCG_KEY_F2;   case SDLK_F3: return OCG_KEY_F3;
    case SDLK_F4: return OCG_KEY_F4;   case SDLK_F5: return OCG_KEY_F5;   case SDLK_F6: return OCG_KEY_F6;
    case SDLK_F7: return OCG_KEY_F7;   case SDLK_F8: return OCG_KEY_F8;   case SDLK_F9: return OCG_KEY_F9;
    case SDLK_F10: return OCG_KEY_F10; case SDLK_F11: return OCG_KEY_F11; case SDLK_F12: return OCG_KEY_F12;
    case SDLK_SLASH: case SDLK_QUESTION: return OCG_KEY_SLASH;
    case SDLK_BACKSLASH: case SDLK_PIPE: return OCG_KEY_BACKSLASH;
    case SDLK_COMMA:     return OCG_KEY_COMMA;
    case SDLK_MINUS: case SDLK_KP_MINUS: return OCG_KEY_MINUS;
    case SDLK_EQUALS: case SDLK_PLUS: case SDLK_KP_PLUS: return OCG_KEY_PLUS;
    default:             return OCG_KEY_NONE;
    }
}

#endif /* OCG_KEYS_H */
