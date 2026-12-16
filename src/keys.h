#ifndef KEYS_H
#define KEYS_H

#include <stdio.h>

// Keys the line editor understands. Plain bytes (letters, Ctrl+letter as
// 1..26, Backspace 127) are their own codes; everything that arrives as an
// escape sequence gets a code from 256 up. Alt+x is KEY_ALT + 'x'.
enum {
  KEY_NONE = -1,
  KEY_UP = 256, KEY_DOWN, KEY_LEFT, KEY_RIGHT, KEY_HOME, KEY_END,
  KEY_DELETE, KEY_INSERT, KEY_PAGE_UP, KEY_PAGE_DOWN,
  KEY_CTRL_UP, KEY_CTRL_DOWN, KEY_CTRL_LEFT, KEY_CTRL_RIGHT,
  KEY_ALT_UP, KEY_ALT_DOWN, KEY_ALT_LEFT, KEY_ALT_RIGHT,
  KEY_SHIFT_UP, KEY_SHIFT_DOWN, KEY_SHIFT_LEFT, KEY_SHIFT_RIGHT,
  KEY_SHIFT_TAB, KEY_ESCAPE_ALONE, KEY_CTRL_DELETE, KEY_ALT_BACKSPACE,
  KEY_F1, KEY_F12 = KEY_F1 + 11,
  KEY_ALT = 512,          // + the character
  KEY_LIMIT = 768
};

// What a key does. `bind` uses the names in keys.c.
typedef enum {
  ACT_NONE,
  ACT_SELF_INSERT,
  ACT_ACCEPT_LINE,
  ACT_COMPLETE,
  ACT_COMPLETE_PREVIOUS,
  ACT_ACCEPT_SUGGESTION,
  ACT_ACCEPT_SUGGESTION_WORD,
  ACT_FZF_COMPLETE,
  ACT_HISTORY_SEARCH,
  ACT_HISTORY_PREVIOUS,
  ACT_HISTORY_NEXT,
  ACT_BACKWARD_CHAR,
  ACT_FORWARD_CHAR,
  ACT_BEGINNING_OF_LINE,
  ACT_END_OF_LINE,
  ACT_BACKWARD_WORD,
  ACT_FORWARD_WORD,
  ACT_PREVD_OR_BACKWARD_WORD,
  ACT_NEXTD_OR_FORWARD_WORD,
  ACT_DELETE_CHAR,
  ACT_DELETE_OR_EXIT,
  ACT_BACKWARD_DELETE_CHAR,
  ACT_KILL_LINE,
  ACT_BACKWARD_KILL_LINE,
  ACT_BACKWARD_KILL_WORD,
  ACT_KILL_WORD,
  ACT_CLEAR_SCREEN,
  ACT_CANCEL_LINE,
  ACT_CANCEL,
  ACT_INSERT_LAST_ARGUMENT,
  ACT_COUNT
}KeyAction;

// The action bound to `key` (ACT_SELF_INSERT for plain characters).
KeyAction keys_action(int key);

// "ctrl-r", "shift-tab", "alt-.", "f5", "up", "x"... -> key code, or
// KEY_NONE.
int keys_parse(const char *name);
// key code -> its name, into `out`.
void keys_name(int key, char *out, size_t size);

// `bind`:   bind                 list the bindings
//           bind -l              list the actions
//           bind KEY ACTION      bind a key (in tarshrc to keep it)
//           bind KEY none        unbind
int keys_builtin(int argc, char **argv);

#endif
