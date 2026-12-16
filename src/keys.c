#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>

#include "keys.h"

static const struct {
  KeyAction action;
  const char *name;
  const char *about;
} actions[] = {
  { ACT_NONE, "none", "do nothing (unbinds the key)" },
  { ACT_ACCEPT_LINE, "accept-line", "run the line (in the Tab menu: take the highlighted item)" },
  { ACT_COMPLETE, "complete", "Tab menu: complete the word, then move through the choices" },
  { ACT_COMPLETE_PREVIOUS, "complete-previous", "Tab menu: the previous choice" },
  { ACT_ACCEPT_SUGGESTION, "accept-suggestion", "take the grey suggestion (or the best completion)" },
  { ACT_ACCEPT_SUGGESTION_WORD, "accept-suggestion-word", "take one word of the grey suggestion" },
  { ACT_FZF_COMPLETE, "fzf-complete", "pick with fzf, searching everywhere" },
  { ACT_HISTORY_SEARCH, "history-search", "search history with fzf" },
  { ACT_HISTORY_PREVIOUS, "history-previous", "older history (matching what's typed)" },
  { ACT_HISTORY_NEXT, "history-next", "newer history" },
  { ACT_BACKWARD_CHAR, "backward-char", "cursor left" },
  { ACT_FORWARD_CHAR, "forward-char", "cursor right (at the end: take the suggestion)" },
  { ACT_BEGINNING_OF_LINE, "beginning-of-line", "cursor to the start" },
  { ACT_END_OF_LINE, "end-of-line", "cursor to the end (at the end: take the suggestion)" },
  { ACT_BACKWARD_WORD, "backward-word", "cursor one word left" },
  { ACT_FORWARD_WORD, "forward-word", "cursor one word right (at the end: one suggested word)" },
  { ACT_PREVD_OR_BACKWARD_WORD, "prevd-or-backward-word", "empty line: previous folder; else a word left" },
  { ACT_NEXTD_OR_FORWARD_WORD, "nextd-or-forward-word", "empty line: next folder; else a word right" },
  { ACT_DELETE_CHAR, "delete-char", "delete the character under the cursor" },
  { ACT_DELETE_OR_EXIT, "delete-char-or-exit", "delete under the cursor; on an empty line exit" },
  { ACT_BACKWARD_DELETE_CHAR, "backward-delete-char", "delete the character before the cursor" },
  { ACT_KILL_LINE, "kill-line", "delete to the end of the line" },
  { ACT_BACKWARD_KILL_LINE, "backward-kill-line", "delete to the start of the line" },
  { ACT_BACKWARD_KILL_WORD, "backward-kill-word", "delete the word before the cursor" },
  { ACT_KILL_WORD, "kill-word", "delete the word after the cursor" },
  { ACT_CLEAR_SCREEN, "clear-screen", "clear the screen" },
  { ACT_CANCEL_LINE, "cancel-line", "abandon the line (^C)" },
  { ACT_CANCEL, "cancel", "close the Tab menu, putting the word back" },
  { ACT_INSERT_LAST_ARGUMENT, "insert-last-argument", "the last word of the previous command" },
};

#define ACTION_TOTAL ((int)(sizeof(actions) / sizeof(actions[0])))

static const struct {
  int key;
  const char *name;
} key_names[] = {
  { '\t', "tab" }, { '\r', "enter" }, { '\n', "ctrl-j" }, { 127, "backspace" }, { ' ', "space" },
  { KEY_SHIFT_TAB, "shift-tab" }, { KEY_ESCAPE_ALONE, "escape" },
  { KEY_UP, "up" }, { KEY_DOWN, "down" }, { KEY_LEFT, "left" }, { KEY_RIGHT, "right" },
  { KEY_HOME, "home" }, { KEY_END, "end" }, { KEY_DELETE, "delete" }, { KEY_INSERT, "insert" },
  { KEY_PAGE_UP, "pageup" }, { KEY_PAGE_DOWN, "pagedown" },
  { KEY_CTRL_UP, "ctrl-up" }, { KEY_CTRL_DOWN, "ctrl-down" },
  { KEY_CTRL_LEFT, "ctrl-left" }, { KEY_CTRL_RIGHT, "ctrl-right" },
  { KEY_ALT_UP, "alt-up" }, { KEY_ALT_DOWN, "alt-down" },
  { KEY_ALT_LEFT, "alt-left" }, { KEY_ALT_RIGHT, "alt-right" },
  { KEY_SHIFT_UP, "shift-up" }, { KEY_SHIFT_DOWN, "shift-down" },
  { KEY_SHIFT_LEFT, "shift-left" }, { KEY_SHIFT_RIGHT, "shift-right" },
  { KEY_CTRL_DELETE, "ctrl-delete" }, { KEY_ALT_BACKSPACE, "alt-backspace" },
};

#define KEY_NAME_TOTAL ((int)(sizeof(key_names) / sizeof(key_names[0])))

static KeyAction bindings[KEY_LIMIT];
static int ready = 0;

static void bind_default(int key, KeyAction action) {
  if (key >= 0 && key < KEY_LIMIT) bindings[key] = action;
}

static void load_defaults(void) {
  for (int i = 0;i < KEY_LIMIT;i++) bindings[i] = ACT_NONE;
  for (int c = 32;c < 127;c++) bindings[c] = ACT_SELF_INSERT;
  for (int c = 128;c < 256;c++) bindings[c] = ACT_SELF_INSERT;   // UTF-8 bytes

  bind_default('\r', ACT_ACCEPT_LINE);
  bind_default('\n', ACT_ACCEPT_LINE);
  bind_default('\t', ACT_COMPLETE);
  bind_default(KEY_SHIFT_TAB, ACT_ACCEPT_SUGGESTION);
  bind_default(KEY_ESCAPE_ALONE, ACT_CANCEL);
  bind_default(0x14, ACT_FZF_COMPLETE);              // ctrl-t
  bind_default(0x12, ACT_HISTORY_SEARCH);            // ctrl-r
  bind_default(KEY_UP, ACT_HISTORY_PREVIOUS);
  bind_default(0x10, ACT_HISTORY_PREVIOUS);          // ctrl-p
  bind_default(KEY_DOWN, ACT_HISTORY_NEXT);
  bind_default(0x0e, ACT_HISTORY_NEXT);              // ctrl-n
  bind_default(KEY_LEFT, ACT_BACKWARD_CHAR);
  bind_default(0x02, ACT_BACKWARD_CHAR);             // ctrl-b
  bind_default(KEY_RIGHT, ACT_FORWARD_CHAR);
  bind_default(0x06, ACT_FORWARD_CHAR);              // ctrl-f
  bind_default(KEY_HOME, ACT_BEGINNING_OF_LINE);
  bind_default(0x01, ACT_BEGINNING_OF_LINE);         // ctrl-a
  bind_default(KEY_END, ACT_END_OF_LINE);
  bind_default(0x05, ACT_END_OF_LINE);               // ctrl-e
  bind_default(KEY_CTRL_LEFT, ACT_BACKWARD_WORD);
  bind_default(KEY_ALT + 'b', ACT_BACKWARD_WORD);
  bind_default(KEY_CTRL_RIGHT, ACT_FORWARD_WORD);
  bind_default(KEY_ALT + 'f', ACT_ACCEPT_SUGGESTION_WORD);
  bind_default(KEY_ALT_LEFT, ACT_PREVD_OR_BACKWARD_WORD);
  bind_default(KEY_ALT_RIGHT, ACT_NEXTD_OR_FORWARD_WORD);
  bind_default(KEY_DELETE, ACT_DELETE_CHAR);
  bind_default(0x04, ACT_DELETE_OR_EXIT);            // ctrl-d
  bind_default(127, ACT_BACKWARD_DELETE_CHAR);
  bind_default(0x08, ACT_BACKWARD_DELETE_CHAR);      // ctrl-h
  bind_default(0x0b, ACT_KILL_LINE);                 // ctrl-k
  bind_default(0x15, ACT_BACKWARD_KILL_LINE);        // ctrl-u
  bind_default(0x17, ACT_BACKWARD_KILL_WORD);        // ctrl-w
  bind_default(KEY_ALT_BACKSPACE, ACT_BACKWARD_KILL_WORD);
  bind_default(KEY_ALT + 'd', ACT_KILL_WORD);
  bind_default(KEY_CTRL_DELETE, ACT_KILL_WORD);
  bind_default(0x0c, ACT_CLEAR_SCREEN);              // ctrl-l
  bind_default(0x03, ACT_CANCEL_LINE);               // ctrl-c
  bind_default(KEY_ALT + '.', ACT_INSERT_LAST_ARGUMENT);
  bind_default(KEY_ALT + '_', ACT_INSERT_LAST_ARGUMENT);
  ready = 1;
}

KeyAction keys_action(int key) {
  if (!ready) load_defaults();
  if (key < 0 || key >= KEY_LIMIT) return ACT_NONE;
  return bindings[key];
}

int keys_parse(const char *name) {
  if (name == NULL || name[0] == '\0') return KEY_NONE;
  for (int i = 0;i < KEY_NAME_TOTAL;i++) {
    if (strcasecmp(key_names[i].name, name) == 0) return key_names[i].key;
  }
  // Common spellings: C-r, ^R, M-f, \e., S-Tab
  char lowered[64];
  size_t length = strlen(name);
  if (length >= sizeof(lowered)) return KEY_NONE;
  for (size_t i = 0;i <= length;i++) lowered[i] = (char)tolower((unsigned char)name[i]);
  if (!strcmp(lowered, "s-tab") || !strcmp(lowered, "backtab")) return KEY_SHIFT_TAB;
  if (!strcmp(lowered, "esc")) return KEY_ESCAPE_ALONE;
  if (!strcmp(lowered, "return")) return '\r';
  if (!strcmp(lowered, "del")) return KEY_DELETE;
  if (lowered[0] == 'f' && isdigit((unsigned char)lowered[1])) {
    int number = atoi(lowered + 1);
    if (number >= 1 && number <= 12) return KEY_F1 + number - 1;
  }
  const char *rest = NULL;
  int ctrl = 0, alt = 0;
  if (!strncmp(lowered, "ctrl-", 5)) { ctrl = 1; rest = name + 5; }
  else if (!strncmp(lowered, "c-", 2)) { ctrl = 1; rest = name + 2; }
  else if (lowered[0] == '^' && length == 2) { ctrl = 1; rest = name + 1; }
  else if (!strncmp(lowered, "alt-", 4)) { alt = 1; rest = name + 4; }
  else if (!strncmp(lowered, "m-", 2)) { alt = 1; rest = name + 2; }
  if (ctrl && rest && strlen(rest) == 1) {
    char c = (char)tolower((unsigned char)rest[0]);
    if (c >= 'a' && c <= 'z') return c - 'a' + 1;
    if (c == ' ' || c == '@') return 0;
    return KEY_NONE;
  }
  if (alt && rest && strlen(rest) == 1) return KEY_ALT + (unsigned char)rest[0];
  if (length == 1) return (unsigned char)name[0];
  return KEY_NONE;
}

void keys_name(int key, char *out, size_t size) {
  for (int i = 0;i < KEY_NAME_TOTAL;i++) {
    if (key_names[i].key == key) {
      snprintf(out, size, "%s", key_names[i].name);
      return;
    }
  }
  if (key >= KEY_F1 && key <= KEY_F12) snprintf(out, size, "f%d", key - KEY_F1 + 1);
  else if (key >= KEY_ALT && key < KEY_LIMIT) snprintf(out, size, "alt-%c", key - KEY_ALT);
  else if (key == 0) snprintf(out, size, "ctrl-space");
  else if (key > 0 && key < 27) snprintf(out, size, "ctrl-%c", 'a' + key - 1);
  else snprintf(out, size, "%c", key);
}

static KeyAction action_named(const char *name) {
  for (int i = 0;i < ACTION_TOTAL;i++) {
    if (strcmp(actions[i].name, name) == 0) return actions[i].action;
  }
  return ACT_COUNT;
}

static const char *action_name(KeyAction action) {
  for (int i = 0;i < ACTION_TOTAL;i++) {
    if (actions[i].action == action) return actions[i].name;
  }
  return "?";
}

int keys_builtin(int argc, char **argv) {
  if (!ready) load_defaults();
  if (argc >= 2 && (!strcmp(argv[1], "-l") || !strcmp(argv[1], "--list"))) {
    for (int i = 0;i < ACTION_TOTAL;i++) {
      printf("  %-24s %s\n", actions[i].name, actions[i].about);
    }
    return 0;
  }
  if (argc >= 2 && (!strcmp(argv[1], "-h") || !strcmp(argv[1], "--help"))) {
    printf("usage: bind                 show what each key does\n"
           "       bind -l              list the actions\n"
           "       bind KEY ACTION      e.g. bind ctrl-f accept-suggestion\n"
           "       bind KEY none        unbind a key\n"
           "       bind --reset         back to the defaults\n"
           "keys: tab shift-tab enter escape space backspace delete up down left right\n"
           "      home end pageup pagedown f1..f12, ctrl-x, alt-x, ctrl-left, alt-right ...\n"
           "Put bind lines in ~/.config/tarsh/tarshrc to keep them.\n");
    return 0;
  }
  if (argc >= 2 && !strcmp(argv[1], "--reset")) {
    load_defaults();
    return 0;
  }
  if (argc == 1 || argc == 2) {
    int only = argc == 2 ? keys_parse(argv[1]) : KEY_NONE;
    if (argc == 2 && only == KEY_NONE) {
      fprintf(stderr, "bind: unknown key '%s' (bind --help lists them)\n", argv[1]);
      return 1;
    }
    for (int key = 0;key < KEY_LIMIT;key++) {
      if (argc == 2 && key != only) continue;
      KeyAction action = bindings[key];
      if (action == ACT_SELF_INSERT || (action == ACT_NONE && argc == 1)) continue;
      char name[32];
      keys_name(key, name, sizeof(name));
      printf("bind %-14s %s\n", name, action_name(action));
    }
    return 0;
  }
  if (argc != 3) {
    fprintf(stderr, "bind: usage: bind KEY ACTION (bind --help)\n");
    return 2;
  }
  int key = keys_parse(argv[1]);
  if (key == KEY_NONE || key >= KEY_LIMIT) {
    fprintf(stderr, "bind: unknown key '%s' (bind --help lists them)\n", argv[1]);
    return 1;
  }
  KeyAction action = action_named(argv[2]);
  if (action == ACT_COUNT) {
    fprintf(stderr, "bind: unknown action '%s' (bind -l lists them)\n", argv[2]);
    return 1;
  }
  bindings[key] = action;
  return 0;
}
