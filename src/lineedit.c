#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <termios.h>
#include <poll.h>
#include <errno.h>
#include <limits.h>
#include <signal.h>

#include "lineedit.h"
#include "config.h"
#include "fzf.h"
#include "complete.h"
#include "keys.h"
#include "fish.h"
#include "highlight.h"
#include "live.h"
#include "pipehint.h"
#include <sys/ioctl.h>
#include "parser.h"
#include "util.h"

#define HISTORY_MAX 1000

#define KEY_CTRL(k) ((k) & 0x1f)
#define KEY_BACKSPACE 127
#define KEY_ESCAPE 27

static struct termios original_termios;
static int raw_enabled = 0;

static int highlighting = 1;
static int suggestions = 1;
static int private_mode = 0;

static char *history[HISTORY_MAX];
static int history_count = 0;
static char history_path[PATH_MAX];

// Window resizes: the terminal sends SIGWINCH and the prompt is drawn
// again at the new width (starship's fill and right side depend on it).
static volatile sig_atomic_t resized = 0;
static const char *(*prompt_renderer)(void) = NULL;
static const char *(*right_renderer)(void) = NULL;
static char *owned_prompt = NULL;     // the prompt being shown, when re-renderable

static void on_resize(int signal_number) {
  (void)signal_number;
  resized = 1;
}

static void watch_resizes(void) {
  static int installed = 0;
  if (installed) return;
  struct sigaction action;
  memset(&action, 0, sizeof(action));
  action.sa_handler = on_resize;
  sigemptyset(&action.sa_mask);
  // SA_RESTART keeps reads elsewhere (fzf pickers, pipes) from failing
  // mid-resize; poll() is never restarted, so the key wait still wakes up.
  action.sa_flags = SA_RESTART;
  sigaction(SIGWINCH, &action, NULL);
  installed = 1;
}

// ---------------------------------------------------------------------------
// Terminal mode
// ---------------------------------------------------------------------------

int lineedit_raw_on(void) {
  if (raw_enabled) {
    return 0;
  }
  if (tcgetattr(STDIN_FILENO, &original_termios) != 0) {
    return -1;
  }

  struct termios raw = original_termios;
  // No echo, no line buffering, and Ctrl+C / Ctrl+Z arrive as plain bytes
  // so the editor can decide what they mean.
  raw.c_lflag &= ~(ECHO | ICANON | ISIG | IEXTEN);
  raw.c_iflag &= ~(IXON | ICRNL | BRKINT | INPCK | ISTRIP);
  raw.c_cflag |= CS8;
  raw.c_cc[VMIN] = 1;
  raw.c_cc[VTIME] = 0;

  if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) != 0) {
    return -1;
  }
  raw_enabled = 1;
  return 0;
}

void lineedit_raw_off(void) {
  if (raw_enabled) {
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &original_termios);
    raw_enabled = 0;
  }
}

// ---------------------------------------------------------------------------
// Edit buffer
// ---------------------------------------------------------------------------

static void editbuf_reserve(EditBuffer *line, size_t extra) {
  if (line->length + extra + 1 <= line->capacity) {
    return;
  }
  size_t new_capacity = line->capacity ? line->capacity : 128;
  while (line->length + extra + 1 > new_capacity) {
    new_capacity *= 2;
  }
  char *grown = realloc(line->data, new_capacity);
  if (grown == NULL) {
    perror("tarsh: out of memory");
    exit(EXIT_FAILURE);
  }
  line->data = grown;
  line->capacity = new_capacity;
}

void editbuf_insert(EditBuffer *line, const char *text) {
  size_t length = strlen(text);
  editbuf_reserve(line, length);
  memmove(line->data + line->cursor + length, line->data + line->cursor,
          line->length - line->cursor + 1);
  memcpy(line->data + line->cursor, text, length);
  line->length += length;
  line->cursor += length;
}

void editbuf_delete_before(EditBuffer *line, size_t count) {
  if (count > line->cursor) {
    count = line->cursor;
  }
  memmove(line->data + line->cursor - count, line->data + line->cursor,
          line->length - line->cursor + 1);
  line->cursor -= count;
  line->length -= count;
}

static void editbuf_set(EditBuffer *line, const char *text) {
  line->length = 0;
  line->cursor = 0;
  line->data[0] = '\0';
  editbuf_insert(line, text);
}

// UTF-8 continuation bytes look like 10xxxxxx; skip over them so the
// cursor always lands on a whole character.
static int is_continuation(char c) {
  return ((unsigned char)c & 0xC0) == 0x80;
}

static size_t previous_codepoint(const EditBuffer *line, size_t at) {
  if (at == 0) {
    return 0;
  }
  at--;
  while (at > 0 && is_continuation(line->data[at])) {
    at--;
  }
  return at;
}

static unsigned codepoint_at(const EditBuffer *line, size_t at) {
  unsigned codepoint = 0;
  if (at < line->length) utf8_decode(line->data + at, line->length - at, &codepoint);
  return codepoint;
}

// One step left or right moves over a whole character, accents and other
// combining marks included (they take no column of their own).
static size_t previous_char(const EditBuffer *line, size_t at) {
  at = previous_codepoint(line, at);
  while (at > 0 && char_columns(codepoint_at(line, at)) == 0) {
    at = previous_codepoint(line, at);
  }
  return at;
}

static size_t next_char(const EditBuffer *line, size_t at) {
  if (at >= line->length) {
    return line->length;
  }
  unsigned codepoint;
  at += utf8_decode(line->data + at, line->length - at, &codepoint);
  while (at < line->length) {
    size_t step = utf8_decode(line->data + at, line->length - at, &codepoint);
    if (char_columns(codepoint) != 0) break;
    at += step;
  }
  return at;
}

// Columns `text` takes on screen (wide characters count two, color codes
// and other escape sequences zero).
static size_t display_width(const char *text, size_t length) {
  return text_columns(text, length);
}

// Where text lands on screen, the way a terminal wraps it: a character
// that doesn't fit at the end of a row moves to the next one (a wide one
// can leave a gap). `column` may end equal to `columns`: the row is full
// and the terminal is waiting to wrap.
static void layout_advance(const char *text, size_t length, int columns, int *row, int *column) {
  for (size_t i = 0;i < length;) {
    if (text[i] == '\x1b') {
      i += escape_length(text + i, length - i);
      continue;
    }
    unsigned codepoint;
    i += utf8_decode(text + i, length - i, &codepoint);
    int width = text[i - 1] == '\t' ? 1 : char_columns(codepoint);
    if (width == 0) continue;
    if (*column + width > columns) {
      (*row)++;
      *column = 0;
    }
    *column += width;
  }
}

// ---------------------------------------------------------------------------
// Drawing
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// Below the line: the pipeline hint and the live preview
// ---------------------------------------------------------------------------

static char *preview_text = NULL;     // last preview output
static char *preview_for = NULL;      // the line it belongs to
static int preview_total = 0;
static int preview_failed = 0;
static char preview_note[512];        // "would write this to pids.txt"
static int below_off = 0;             // set while finishing a line

static void preview_clear(void) {
  free(preview_text);
  free(preview_for);
  preview_text = NULL;
  preview_for = NULL;
}

static int terminal_width(void) {
  struct winsize size;
  if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &size) == 0 && size.ws_col > 10) return size.ws_col;
  return 80;
}

// Copies `text` into `out`, keeping color codes, stopping after `width`
// visible columns (tabs become spaces).
static void clip(const char *text, int width, char *out, size_t size) {
  size_t used = 0;
  int columns = 0;
  for (size_t i = 0;text[i] && used < size - 16;i++) {
    if (text[i] == '\x1b' && text[i + 1] == '[') {
      size_t j = i + 2;
      while (text[j] && text[j] != 'm') j++;
      if (!text[j]) break;
      memcpy(out + used, text + i, j - i + 1);
      used += j - i + 1;
      i = j;
      continue;
    }
    if (text[i] == '\x1b') {
      i += escape_length(text + i, strlen(text + i)) - 1;
      continue;
    }
    unsigned codepoint;
    size_t step = utf8_decode(text + i, strlen(text + i), &codepoint);
    int char_width = text[i] == '\t' ? 1 : char_columns(codepoint);
    if (columns + char_width > width) break;
    if (used + step >= size - 16) break;
    columns += char_width;
    if (text[i] == '\t') out[used++] = ' ';
    else {
      memcpy(out + used, text + i, step);
      used += step;
    }
    i += step - 1;
  }
  memcpy(out + used, "\x1b[0m", 5);
  out[used + 4] = '\0';
}

#define MAX_BELOW 40

// ---------------------------------------------------------------------------
// The Tab menu: what fits the word, shown under the line
// ---------------------------------------------------------------------------

static CompletionSet menu;            // the choices
static int menu_open = 0;
static int menu_selected = -1;        // -1: none yet (the word as typed)
static char *menu_typed = NULL;       // the word as typed, for Escape
static int menu_columns = 1;          // as last drawn (Up/Down move a row)

static int terminal_height(void) {
  struct winsize size;
  if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &size) == 0 && size.ws_row > 4) return size.ws_row;
  return 24;
}

// What a choice shows as: without the folder already typed ("src/" for
// src/ma), folders with "/".
static void menu_label(const Completion *item, char *out, size_t size) {
  const char *text = item->text;
  const char *slash = menu.word ? strrchr(menu.word, '/') : NULL;
  if (slash != NULL) {
    size_t folder = slash - menu.word + 1;
    if (strncmp(text, menu.word, folder) == 0 && text[folder] != '\0') text += folder;
  }
  snprintf(out, size, "%s%s", text, item->is_dir ? "/" : "");
}

static int compose_menu(char below[][1024], int room) {
  if (!menu_open || menu.count == 0 || room <= 0) return 0;
  int width = terminal_width() - 3;
  int max_rows = terminal_height() / 2 - 2;
  if (max_rows > 12) max_rows = 12;
  if (max_rows < 3) max_rows = 3;
  if (max_rows > room - 1) max_rows = room - 1;
  if (max_rows < 1) return 0;

  int described = 0;
  int longest = 1;
  for (int i = 0;i < menu.count;i++) {
    char label[512];
    menu_label(&menu.items[i], label, sizeof(label));
    int columns = (int)display_width(label, strlen(label));
    if (columns > longest) longest = columns;
    if (menu.items[i].description[0]) described = 1;
  }

  int count = 0;
  int per_row, rows_total, top_row;
  if (described) {
    // One per row: the choice, then what it is.
    per_row = 1;
    if (longest > width / 2) longest = width / 2;
  }
  else {
    int cell = longest + 2;
    if (cell > width) cell = width;
    per_row = width / cell;
    if (per_row < 1) per_row = 1;
  }
  menu_columns = per_row;
  rows_total = (menu.count + per_row - 1) / per_row;
  int selected_row = menu_selected < 0 ? 0 : menu_selected / per_row;
  top_row = (selected_row / max_rows) * max_rows;
  int shown_rows = rows_total - top_row < max_rows ? rows_total - top_row : max_rows;

  for (int r = 0;r < shown_rows;r++) {
    char row[4096];
    size_t used = 0;
    row[0] = '\0';
    for (int c = 0;c < per_row;c++) {
      int index = (top_row + r) * per_row + c;
      if (index >= menu.count) break;
      const Completion *item = &menu.items[index];
      char label[512];
      menu_label(item, label, sizeof(label));
      int label_columns = (int)display_width(label, strlen(label));
      const char *style = index == menu_selected ? "\x1b[7m" : item->is_dir ? "\x1b[1;34m" :
                          item->text[0] == '-' ? "\x1b[36m" : "";
      used += snprintf(row + used, sizeof(row) - used, "%s%s", style, label);
      if (described) {
        int pad = longest - label_columns;
        if (pad < 0) pad = 0;
        used += snprintf(row + used, sizeof(row) - used, "%*s\x1b[0m  \x1b[2m%s\x1b[0m", pad, "",
                         item->description);
      }
      else {
        int pad = longest - label_columns;
        if (pad < 0) pad = 0;
        used += snprintf(row + used, sizeof(row) - used, "%*s\x1b[0m  ", pad, "");
      }
      if (used >= sizeof(row) - 64) break;
    }
    clip(row, width, below[count++], 1024);
  }
  if (rows_total > shown_rows || menu_selected < 0) {
    char footer[256];
    if (rows_total > shown_rows) {
      snprintf(footer, sizeof(footer), "\x1b[2m%d choices, page %d of %d  (Tab/arrows move, Enter takes, Esc closes)\x1b[0m",
               menu.count, top_row / max_rows + 1, (rows_total + max_rows - 1) / max_rows);
    }
    else {
      snprintf(footer, sizeof(footer), "\x1b[2m%d choice%s  (Tab/arrows move, Enter takes, Esc closes)\x1b[0m", menu.count, menu.count == 1 ? "" : "s");
    }
    clip(footer, width, below[count++], 1024);
  }
  return count;
}

// The lines to show under the input line. Returns how many.
static int compose_below(const EditBuffer *line, char below[][1024]) {
  if (below_off) return 0;
  int count = compose_menu(below, MAX_BELOW);
  if (count > 0 || line->length == 0) return count;
  int width = terminal_width() - 3;

  if (live_hints_enabled()) {
    char *hint = pipehint_summary(line->data);
    if (hint) {
      // Wrap at the arrows so every step, and the expected output at the
      // end, stays readable (up to 6 lines).
      char row[2048];
      size_t row_used = 0;
      int row_columns = 0;
      int lines_used = 0;
      const char *cursor = hint;
      row_used = snprintf(row, sizeof(row), "\x1b[2m\u21B3 ");
      row_columns = 2;
      while (*cursor && lines_used < 6) {
        // Next piece: up to (and including) the next arrow, or the rest.
        const char *arrow = strstr(cursor + 1, " \u2192 ");
        const char *result = strstr(cursor + 1, "  \u21D2 ");
        const char *end = arrow;
        if (result && (!end || result < end)) end = result;
        size_t length = end ? (size_t)(end - cursor) : strlen(cursor);
        int piece_columns = (int)display_width(cursor, length);
        if (row_columns + piece_columns > width && row_columns > 2) {
          clip(row, width, below[count++], 1024);
          lines_used++;
          row_used = snprintf(row, sizeof(row), "\x1b[2m  ");
          row_columns = 2;
          while (*cursor == ' ') { cursor++; length--; }
          piece_columns = (int)display_width(cursor, length);
        }
        // A step too long for a row of its own wraps between words.
        size_t done = 0;
        while (done < length && lines_used < 6) {
          size_t word = done;
          while (word < length && cursor[word] == ' ') word++;
          while (word < length && cursor[word] != ' ') word++;
          int word_columns = (int)display_width(cursor + done, word - done);
          if (row_columns + word_columns > width && row_columns > 2) {
            clip(row, width, below[count++], 1024);
            lines_used++;
            row_used = snprintf(row, sizeof(row), "\x1b[2m    ");
            row_columns = 4;
            while (done < word && cursor[done] == ' ') done++;
            word_columns = (int)display_width(cursor + done, word - done);
          }
          if (row_used + (word - done) < sizeof(row) - 16) {
            memcpy(row + row_used, cursor + done, word - done);
            row_used += word - done;
            row[row_used] = '\0';
            row_columns += word_columns;
          }
          done = word;
        }
        cursor += length;
      }
      if (row_columns > 2 && lines_used < 6) clip(row, width, below[count++], 1024);
      free(hint);
    }
  }

  if (preview_text != NULL && preview_for != NULL) {
    char header[1024];
    int shown = 0;
    for (const char *c = preview_text;*c;c++) if (*c == '\n') shown++;
    if (preview_text[0] && preview_text[strlen(preview_text) - 1] != '\n') shown++;
    int stale = strcmp(preview_for, line->data) != 0;
    if (preview_failed) snprintf(header, sizeof(header), "\x1b[2;33m\u25B8 live%s:\x1b[0m", stale ? " (updating)" : "");
    else if (preview_total == 0) snprintf(header, sizeof(header), "\x1b[2m\u25B8 live%s: no output\x1b[0m", stale ? " (updating)" : "");
    else if (preview_total > shown) snprintf(header, sizeof(header), "\x1b[2m\u25B8 live%s: first %d of %s%d lines\x1b[0m", stale ? " (updating)" : "", shown, preview_total > 60 ? "more than " : "", preview_total > 60 ? 50 : preview_total);
    else snprintf(header, sizeof(header), "\x1b[2m\u25B8 live%s: %d line%s\x1b[0m", stale ? " (updating)" : "", shown, shown == 1 ? "" : "s");
    if (preview_note[0] && !preview_failed) {
      size_t used = strlen(header);
      snprintf(header + used, sizeof(header) - used, "\x1b[2;36m (%s)\x1b[0m", preview_note);
    }
    clip(header, width, below[count++], 1024);

    const char *cursor = preview_text;
    while (*cursor && count < MAX_BELOW) {
      size_t length = strcspn(cursor, "\n");
      char row[2048];
      snprintf(row, sizeof(row), "%s\u2502 %.*s", preview_failed ? "\x1b[33m" : "\x1b[2m\x1b[0m", (int)(length < 1900 ? length : 1900), cursor);
      clip(row, width, below[count++], 1024);
      cursor += length;
      if (*cursor == '\n') cursor++;
    }
  }
  return count;
}

// Decides whether the line has a fresh preview coming.
static int preview_wanted(const EditBuffer *line) {
  if (!live_enabled() || line->length == 0) {
    return 0;
  }
  if (!live_eligible(line->data, NULL, 0)) {
    preview_clear();
    return 0;
  }
  // A lone echo/ls/cat shows nothing you won't see anyway; previews are
  // for pipelines and for commands that filter or transform.
  if (strpbrk(line->data, "|>;&$`") == NULL) {
    static const char *plain[] = { "echo", "printf", "cat", "ls", "seq", NULL };
    size_t word = strspn(line->data, " ");
    size_t length = strcspn(line->data + word, " ");
    for (int i = 0;plain[i];i++) {
      if (strlen(plain[i]) == length && strncmp(line->data + word, plain[i], length) == 0) {
        preview_clear();
        return 0;
      }
    }
  }
  return preview_for == NULL || strcmp(preview_for, line->data) != 0;
}

static void preview_update(const EditBuffer *line) {
  int total = 0, failed = 0;
  char *output = live_run(line->data, live_lines(), &total, &failed);
  free(preview_text);
  free(preview_for);
  preview_text = output ? output : strdup("(couldn't run the preview)");
  preview_for = strdup(line->data);
  preview_total = total;
  preview_failed = failed || output == NULL;
  snprintf(preview_note, sizeof(preview_note), "%s", live_last_note());
}

// Which row of the input (counting from the prompt's row) the cursor was
// left on by the last redraw, so the next one can start from the top even
// when the line has wrapped onto several rows.
static int cursor_row = 0;
// The last row the input reached in that redraw.
static int last_end_row = 0;

// The right-hand prompt (starship's right_format, RIGHT_FORMAT), or "".
static char right_prompt[2048];

void lineedit_set_right_prompt(const char *text) {
  size_t kept = 0;
  // One row only: anything after a newline is dropped.
  for (size_t i = 0;text != NULL && text[i] && text[i] != '\n' && kept < sizeof(right_prompt) - 1;i++) {
    if (text[i] != '\r') right_prompt[kept++] = text[i];
  }
  right_prompt[kept] = '\0';
}

// Draws the prompt and the line (highlighted, possibly wrapping over
// several rows), the grey autosuggestion, the right prompt, and the
// hint/preview below.
static void refresh_line_with(const char *prompt, const EditBuffer *line, const char *suggestion) {
  char *shown = highlighting ? highlight_line(line->data) : NULL;
  const char *body = shown ? shown : line->data;
  if (suggestion == NULL || line->cursor != line->length) {
    suggestion = "";
  }
  int columns = terminal_width();

  static char below[MAX_BELOW][1024];
  int below_count = compose_below(line, below);
  size_t frame_size = strlen(prompt) + strlen(body) + strlen(suggestion) + strlen(right_prompt) + 256;
  for (int i = 0;i < below_count;i++) frame_size += strlen(below[i]) + 8;
  char *frame = malloc(frame_size);
  if (frame == NULL) {
    free(shown);
    return;
  }

  // Where everything lands, worked out the way the terminal will wrap it.
  int end_row = 0, end_column = 0;
  layout_advance(prompt, strlen(prompt), columns, &end_row, &end_column);
  int target_row = end_row, target_column = end_column;
  layout_advance(line->data, line->cursor, columns, &target_row, &target_column);
  if (line->cursor < line->length) {
    // The cursor sits on the next character, which may itself wrap.
    unsigned codepoint;
    utf8_decode(line->data + line->cursor, line->length - line->cursor, &codepoint);
    int width = char_columns(codepoint);
    if (target_column + (width > 0 ? width : 1) > columns) {
      target_row++;
      target_column = 0;
    }
  }
  else if (target_column >= columns) {
    target_row++;
    target_column = 0;
  }
  layout_advance(line->data, line->length, columns, &end_row, &end_column);
  layout_advance(suggestion, strlen(suggestion), columns, &end_row, &end_column);

  int used = 0;
  // Back to the prompt's first row, and clear everything from there down.
  if (cursor_row > 0) {
    used += snprintf(frame + used, frame_size - used, "\x1b[%dA", cursor_row);
  }
  used += snprintf(frame + used, frame_size - used, "\r\x1b[J%s%s", prompt, body);
  if (suggestion[0]) {
    used += snprintf(frame + used, frame_size - used, "\x1b[90m%s\x1b[0m", suggestion);
  }

  // The right prompt: on the input row, while everything fits on one row
  // with a gap; it steps aside as soon as the line gets long.
  int right_width = (int)display_width(right_prompt, strlen(right_prompt));
  if (right_width > 0 && end_row == 0 && end_column + 2 + right_width < columns) {
    used += snprintf(frame + used, frame_size - used, "\x1b[%dG%s\x1b[0m", columns - right_width, right_prompt);
  }

  // Exactly filling the last row leaves the terminal waiting to wrap;
  // move down so the arithmetic below holds.
  // (The input itself still ends on the full row: that's where Enter
  // leaves from.)
  last_end_row = end_row;
  if (end_column >= columns) {
    used += snprintf(frame + used, frame_size - used, "\n\r");
    end_row++;
    end_column = 0;
  }
  int row = end_row;

  if (below_count > 0) {
    // Make room first so drawing below never scrolls the screen under us,
    // then come back up and draw.
    for (int i = 0;i < below_count;i++) frame[used++] = '\n';
    used += snprintf(frame + used, frame_size - used, "\x1b[%dA", below_count);
    for (int i = 0;i < below_count;i++) {
      used += snprintf(frame + used, frame_size - used, "\n\r  %s", below[i]);
    }
    row = end_row + below_count;
  }

  // Put the cursor where it belongs.
  if (row > target_row) {
    used += snprintf(frame + used, frame_size - used, "\x1b[%dA", row - target_row);
  }
  used += snprintf(frame + used, frame_size - used, "\r");
  if (target_column > 0) {
    used += snprintf(frame + used, frame_size - used, "\x1b[%dC", target_column);
  }
  cursor_row = target_row;

  if (write(STDOUT_FILENO, frame, used) < 0) {
    // Nothing useful to do if the terminal went away.
  }
  free(frame);
  free(shown);
}

static void refresh_line(const char *prompt, const EditBuffer *line) {
  refresh_line_with(prompt, line, NULL);
}

void lineedit_configure_defaults(FILE *file) {
  fprintf(file, "# Line editing: color the command as you type (red = not found),\n");
  fprintf(file, "# and suggest the rest in grey, from history or completions (Shift+Tab or Right accepts).\n");
  fprintf(file, "HIGHLIGHT=%d\n", highlighting);
  fprintf(file, "AUTOSUGGEST=%d\n", suggestions);
}

int lineedit_configure(const char *key, const char *value) {
  if (strcmp(key, "HIGHLIGHT") == 0) highlighting = atoi(value) != 0;
  else if (strcmp(key, "AUTOSUGGEST") == 0) suggestions = atoi(value) != 0;
  else return 0;
  return 1;
}

void lineedit_set_private(int on) {
  private_mode = on;
}

// ---------------------------------------------------------------------------
// History
// ---------------------------------------------------------------------------

static void history_push(const char *line) {
  if (history_count == HISTORY_MAX) {
    free(history[0]);
    memmove(history, history + 1, (HISTORY_MAX - 1) * sizeof(char *));
    history_count--;
  }
  history[history_count] = strdup(line);
  if (history[history_count] != NULL) {
    history_count++;
  }
}

void lineedit_history_load(void) {
  if (private_mode) {
    return;
  }
  snprintf(history_path, sizeof(history_path), "%s/history", config_directory());

  FILE *file = fopen(history_path, "r");
  if (file == NULL) {
    return;
  }

  char *entry = NULL;
  size_t entry_size = 0;
  while (getline(&entry, &entry_size, file) != -1) {
    entry[strcspn(entry, "\n")] = '\0';
    if (entry[0] != '\0') {
      history_push(entry);
    }
  }
  free(entry);
  fclose(file);
}

void lineedit_history_add(const char *line) {
  // Like bash's ignorespace: a leading space keeps a line out of history.
  if (line[0] == '\0' || line[0] == ' ') {
    return;
  }
  if (history_count > 0 && strcmp(history[history_count - 1], line) == 0) {
    return;
  }

  history_push(line);

  if (history_path[0] != '\0' && !private_mode) {
    FILE *file = fopen(history_path, "a");
    if (file != NULL) {
      fprintf(file, "%s\n", line);
      fclose(file);
    }
  }
}

static void history_rewrite(void) {
  if (history_path[0] == '\0' || private_mode) {
    return;
  }
  FILE *file = fopen(history_path, "w");
  if (file == NULL) {
    return;
  }
  for (int i = 0;i < history_count;i++) {
    fprintf(file, "%s\n", history[i]);
  }
  fclose(file);
}

int lineedit_history_delete(const char *text) {
  int removed = 0;
  int kept = 0;
  for (int i = 0;i < history_count;i++) {
    if (strstr(history[i], text) != NULL) {
      free(history[i]);
      removed++;
    }
    else {
      history[kept++] = history[i];
    }
  }
  history_count = kept;
  if (removed) {
    history_rewrite();
  }
  return removed;
}

void lineedit_history_clear(void) {
  for (int i = 0;i < history_count;i++) {
    free(history[i]);
  }
  history_count = 0;
  history_rewrite();
}

int lineedit_history_count(void) {
  return history_count;
}

const char *lineedit_history_get(int index) {
  if (index < 0 || index >= history_count) {
    return NULL;
  }
  return history[index];
}

// ---------------------------------------------------------------------------
// Key reading
// ---------------------------------------------------------------------------

static int pushed_back;

static int input_pending(void) {
  if (pushed_back >= 0) return 1;
  struct pollfd poller = { STDIN_FILENO, POLLIN, 0 };
  return poll(&poller, 1, 0) > 0;
}

// A byte read too early (Escape, then a control key) waits here.
static int pushed_back = -1;

static int read_byte(char *out) {
  if (pushed_back >= 0) {
    *out = (char)pushed_back;
    pushed_back = -1;
    return 1;
  }
  while (1) {
    ssize_t result = read(STDIN_FILENO, out, 1);
    if (result == 1) {
      return 1;
    }
    if (result < 0 && errno == EINTR) {
      continue;
    }
    return 0;
  }
}

// Escape sequences arrive as ESC + more bytes; a lone ESC key press does
// not. Wait briefly to tell them apart.
static int read_byte_soon(char *out) {
  if (pushed_back >= 0) return read_byte(out);
  struct pollfd poller = { STDIN_FILENO, POLLIN, 0 };
  if (poll(&poller, 1, 50) <= 0) {
    return 0;
  }
  return read_byte(out);
}

// One key press: a byte, or a code from keys.h for escape sequences.
// Returns -2 when the input is gone.
static int read_key(void) {
  char c;
  if (!read_byte(&c)) return -2;
  if (c != 27) return (unsigned char)c;

  char first;
  if (!read_byte_soon(&first)) return KEY_ESCAPE_ALONE;
  // Alt+key arrives as ESC followed by the key.
  if (first != '[' && first != 'O') {
    if (first == 127 || first == 8) return KEY_ALT_BACKSPACE;
    if ((unsigned char)first < 32) {
      // Escape, then a control key (Ctrl+U, Enter...): two keys.
      pushed_back = (unsigned char)first;
      return KEY_ESCAPE_ALONE;
    }
    return KEY_ALT + (unsigned char)first;
  }
  char second;
  if (!read_byte_soon(&second)) return KEY_ALT + (unsigned char)first;

  if (first == 'O') {
    switch (second) {
      case 'A': return KEY_UP;
      case 'B': return KEY_DOWN;
      case 'C': return KEY_RIGHT;
      case 'D': return KEY_LEFT;
      case 'H': return KEY_HOME;
      case 'F': return KEY_END;
      case 'P': case 'Q': case 'R': case 'S': return KEY_F1 + (second - 'P');
      default: return KEY_NONE;
    }
  }
  switch (second) {
    case 'A': return KEY_UP;
    case 'B': return KEY_DOWN;
    case 'C': return KEY_RIGHT;
    case 'D': return KEY_LEFT;
    case 'H': return KEY_HOME;
    case 'F': return KEY_END;
    case 'Z': return KEY_SHIFT_TAB;
    default: break;
  }
  if (!(second >= '0' && second <= '9')) return KEY_NONE;

  // ESC [ n ~   ESC [ n ; m ~   ESC [ 1 ; m X
  int number = second - '0', modifier = 1, *field = &number;
  char final = 0;
  for (int guard = 0;guard < 16;guard++) {
    char next;
    if (!read_byte_soon(&next)) return KEY_NONE;
    if (next >= '0' && next <= '9') *field = *field * 10 + (next - '0');
    else if (next == ';') { modifier = 0; field = &modifier; }
    else { final = next; break; }
  }
  if (final == '~') {
    switch (number) {
      case 1: case 7: return KEY_HOME;
      case 4: case 8: return KEY_END;
      case 2: return KEY_INSERT;
      case 3: return modifier == 5 ? KEY_CTRL_DELETE : KEY_DELETE;
      case 5: return KEY_PAGE_UP;
      case 6: return KEY_PAGE_DOWN;
      case 11: case 12: case 13: case 14: case 15: return KEY_F1 + number - 11;
      case 17: case 18: case 19: case 20: case 21: return KEY_F1 + 5 + number - 17;
      case 23: case 24: return KEY_F1 + 10 + number - 23;
      default: return KEY_NONE;
    }
  }
  // Modifier 2 is Shift, 3 Alt, 5 Ctrl.
  int arrow = final == 'A' ? 0 : final == 'B' ? 1 : final == 'C' ? 2 : final == 'D' ? 3 : -1;
  if (arrow >= 0) {
    static const int plain[] = { KEY_UP, KEY_DOWN, KEY_RIGHT, KEY_LEFT };
    static const int shift[] = { KEY_SHIFT_UP, KEY_SHIFT_DOWN, KEY_SHIFT_RIGHT, KEY_SHIFT_LEFT };
    static const int alt[] = { KEY_ALT_UP, KEY_ALT_DOWN, KEY_ALT_RIGHT, KEY_ALT_LEFT };
    static const int ctrl[] = { KEY_CTRL_UP, KEY_CTRL_DOWN, KEY_CTRL_RIGHT, KEY_CTRL_LEFT };
    if (modifier == 2) return shift[arrow];
    if (modifier == 3) return alt[arrow];
    if (modifier >= 5) return ctrl[arrow];
    return plain[arrow];
  }
  if (final == 'H') return KEY_HOME;
  if (final == 'F') return KEY_END;
  if (final >= 'P' && final <= 'S') return KEY_F1 + (final - 'P');
  return KEY_NONE;
}

// The grey suggestion worked out from completions (when history has
// none): for the line it was made for.
static char *ghost_line = NULL;
static char *ghost_text = NULL;

static void ghost_clear(void) {
  free(ghost_line);
  free(ghost_text);
  ghost_line = NULL;
  ghost_text = NULL;
}

static const char *history_suggestion(const EditBuffer *line) {
  for (int i = history_count - 1;i >= 0;i--) {
    if (strncmp(history[i], line->data, line->length) == 0 && history[i][line->length] != '\0') {
      return history[i] + line->length;
    }
  }
  return NULL;
}

// The rest of the newest history entry that starts with what's typed, or
// else the rest of the best completion of the word being typed.
static const char *suggestion_for(const EditBuffer *line) {
  if (!suggestions || line->length == 0 || line->cursor != line->length || menu_open) {
    return NULL;
  }
  const char *from_history = history_suggestion(line);
  if (from_history != NULL) return from_history;
  if (ghost_line != NULL && ghost_text != NULL && strcmp(ghost_line, line->data) == 0) {
    return ghost_text;
  }
  return NULL;
}

// The escaped text a choice puts on the line.
static char *choice_text(const Completion *item) {
  char *escaped = complete_escape(item->text);
  if (escaped == NULL) return NULL;
  if (item->is_dir) {
    char *with_slash = malloc(strlen(escaped) + 2);
    if (with_slash != NULL) sprintf(with_slash, "%s/", escaped);
    free(escaped);
    return with_slash;
  }
  return escaped;
}

// Does the grey suggestion need working out for this line?
static int ghost_wanted(const EditBuffer *line) {
  if (!suggestions || menu_open || line->length == 0 || line->cursor != line->length) return 0;
  if (line->data[line->length - 1] == ' ') return 0;
  if (history_suggestion(line) != NULL) return 0;
  return ghost_line == NULL || strcmp(ghost_line, line->data) != 0;
}

static void ghost_update(const EditBuffer *line) {
  ghost_clear();
  ghost_line = strdup(line->data);
  CompletionSet set;
  complete_collect(line, &set, 1);
  const char *typed = line->data + set.word_start;
  size_t typed_length = line->length - set.word_start;
  for (int i = 0;i < set.count && typed_length > 0;i++) {
    if (set.items[i].rank != 0) break;
    char *text = choice_text(&set.items[i]);
    if (text != NULL && strncmp(text, typed, typed_length) == 0 && strlen(text) > typed_length) {
      ghost_text = strdup(text + typed_length);
      free(text);
      break;
    }
    free(text);
  }
  complete_free(&set);
}

// Puts `text` in place of the line from `start` to the cursor.
static void replace_word(EditBuffer *line, size_t start, const char *text) {
  if (line->cursor < start) return;
  editbuf_delete_before(line, line->cursor - start);
  editbuf_insert(line, text);
}

static void menu_close(void) {
  if (menu_open) complete_free(&menu);
  menu_open = 0;
  menu_selected = -1;
  free(menu_typed);
  menu_typed = NULL;
}

// A finished word gets a space after it; folders and `--opt=` keep going.
static void finish_word(EditBuffer *line, const Completion *item) {
  if (item->is_dir) return;
  size_t length = strlen(item->text);
  if (length > 0 && item->text[length - 1] == '=') return;
  if (line->cursor < line->length && line->data[line->cursor] == ' ') {
    line->cursor++;
    return;
  }
  editbuf_insert(line, " ");
}

static void menu_show_selected(EditBuffer *line) {
  if (menu_selected < 0) {
    replace_word(line, menu.word_start, menu_typed ? menu_typed : "");
    return;
  }
  char *text = choice_text(&menu.items[menu_selected]);
  if (text != NULL) replace_word(line, menu.word_start, text);
  free(text);
}

static void menu_move(EditBuffer *line, int step) {
  if (!menu_open || menu.count == 0) return;
  if (menu_selected < 0) {
    menu_selected = step > 0 ? 0 : menu.count - 1;
  }
  else {
    menu_selected += step;
    if (menu_selected >= menu.count) menu_selected = step > 1 ? menu_selected % menu.count : 0;
    if (menu_selected < 0) menu_selected = step < -1 ? (menu_selected + menu.count) % menu.count : menu.count - 1;
  }
  menu_show_selected(line);
}

// Takes the highlighted choice (or the first) and closes the menu.
static void menu_accept(EditBuffer *line) {
  if (!menu_open) return;
  if (menu_selected < 0) {
    menu_selected = 0;
    menu_show_selected(line);
  }
  Completion item = menu.items[menu_selected];
  item.text = strdup(item.text);
  menu_open = 0;
  complete_free(&menu);
  menu_selected = -1;
  free(menu_typed);
  menu_typed = NULL;
  if (item.text != NULL) {
    finish_word(line, &item);
    free(item.text);
  }
}

// Escape: the word goes back to what was typed.
static void menu_cancel(EditBuffer *line) {
  if (!menu_open) return;
  menu_selected = -1;
  menu_show_selected(line);
  menu_close();
}

// Tab: complete the word; with several choices fill in what they share
// and show them all under the line.
static void complete_word(EditBuffer *line, int take_best) {
  if (menu_open) {
    if (take_best) menu_accept(line);
    else menu_move(line, 1);
    return;
  }
  CompletionSet set;
  if (complete_collect(line, &set, 0) == 0) {
    complete_free(&set);
    if (write(STDOUT_FILENO, "\a", 1) < 0) {}
    return;
  }
  if (set.count == 1 || take_best) {
    char *text = choice_text(&set.items[0]);
    if (text != NULL) {
      replace_word(line, set.word_start, text);
      finish_word(line, &set.items[0]);
    }
    free(text);
    complete_free(&set);
    return;
  }

  // What every choice starts with (when they all start with the word).
  size_t common = 0;
  if (set.items[0].rank == 0 && set.items[set.count - 1].rank == 0) {
    common = strlen(set.items[0].text);
    for (int i = 1;i < set.count;i++) {
      size_t j = 0;
      while (j < common && set.items[i].text[j] == set.items[0].text[j]) j++;
      common = j;
    }
  }
  if (common > strlen(set.word)) {
    char *shared = strndup(set.items[0].text, common);
    char *escaped = shared ? complete_escape(shared) : NULL;
    if (escaped != NULL) replace_word(line, set.word_start, escaped);
    free(escaped);
    free(shared);
  }
  menu = set;
  menu_open = 1;
  menu_selected = -1;
  menu_typed = strndup(line->data + menu.word_start, line->cursor - menu.word_start);
}

// While the menu is open, typing narrows it.
static void menu_refilter(EditBuffer *line) {
  if (!menu_open) return;
  menu_close();
  if (line->cursor == 0 || line->data[line->cursor - 1] == ' ') return;
  CompletionSet set;
  if (complete_collect(line, &set, 0) == 0 || set.word[0] == '\0') {
    complete_free(&set);
    return;
  }
  menu = set;
  menu_open = 1;
  menu_selected = -1;
  menu_typed = strndup(line->data + menu.word_start, line->cursor - menu.word_start);
}

// `gco` + space -> `git checkout` when gco is an abbreviation in command
// position.
static void expand_abbreviation(EditBuffer *line) {
  if (line->cursor != line->length || line->length == 0) {
    return;
  }
  size_t start = line->length;
  while (start > 0 && line->data[start - 1] != ' ' && !strchr("|;&(", line->data[start - 1])) {
    start--;
  }
  size_t before = start;
  while (before > 0 && line->data[before - 1] == ' ') {
    before--;
  }
  if (before > 0 && !strchr("|;&(", line->data[before - 1])) {
    return;
  }
  const char *expansion = abbr_get(line->data + start);
  if (expansion == NULL) {
    return;
  }
  editbuf_delete_before(line, line->length - start);
  editbuf_insert(line, expansion);
}

// Alt+. : the last argument of the previous command.
static void insert_last_argument(EditBuffer *line) {
  if (history_count == 0) {
    return;
  }
  ArgList words;
  arglist_init(&words);
  if (parser_split_words(history[history_count - 1], &words) > 0) {
    char *quoted = shell_quote(words.items[words.count - 1]);
    if (quoted) {
      editbuf_insert(line, quoted);
      free(quoted);
    }
  }
  arglist_free(&words);
}

static int history_matches(int index, const char *search) {
  return search == NULL || strstr(history[index], search) != NULL;
}

static size_t word_start_before(const EditBuffer *line, size_t at) {
  while (at > 0 && line->data[at - 1] == ' ') {
    at--;
  }
  while (at > 0 && line->data[at - 1] != ' ') {
    at--;
  }
  return at;
}

static size_t word_end_after(const EditBuffer *line, size_t at) {
  while (at < line->length && line->data[at] == ' ') {
    at++;
  }
  while (at < line->length && line->data[at] != ' ') {
    at++;
  }
  return at;
}

// ---------------------------------------------------------------------------
// Main editing loop
// ---------------------------------------------------------------------------

// Writes the upper lines of a multi-line prompt. Only the last line is
// redrawn while typing.
static void draw_prompt_head(const char *prompt, const char *tail) {
  if (tail > prompt) {
    if (write(STDOUT_FILENO, prompt, tail - prompt) < 0) {}
  }
}

// Waits for a key. Returns 1 when one is ready, 0 when the window was
// resized first (and the prompt can be redrawn).
static int wait_for_key(void) {
  if (pushed_back >= 0) return 1;
  while (1) {
    if (resized && prompt_renderer != NULL) return 0;
    struct pollfd poller = { STDIN_FILENO, POLLIN, 0 };
    int ready = poll(&poller, 1, -1);
    if (ready > 0) return 1;
    if (ready < 0 && errno != EINTR) return 1;  // let read() report it
  }
}

// Rows the text takes once the terminal has wrapped it at `columns`.
static int rows_for(const char *text, size_t length, int columns) {
  int width = (int)display_width(text, length);
  return width == 0 ? 1 : (width + columns - 1) / columns;
}

// The window changed size: the terminal has already re-wrapped what is on
// screen, so work out where the prompt now starts, clear from there, and
// draw a freshly rendered prompt (and the line being typed) in its place.
static void redraw_after_resize(const char **full_prompt, const char **prompt,
                                const EditBuffer *line, const char *suggestion) {
  resized = 0;
  int columns = terminal_width();

  // Every line of the prompt above the input row.
  int rows_above = 0;
  for (const char *start = *full_prompt;start < *prompt;) {
    const char *newline = memchr(start, '\n', *prompt - start);
    if (newline == NULL) break;
    rows_above += rows_for(start, newline - start, columns);
    start = newline + 1;
  }
  // The leading newline (starship's add_newline) left the cursor's old row
  // above everything; that row stays where it is.
  if (**full_prompt == '\n') rows_above--;

  char move[64];
  int up = rows_above + cursor_row;
  int n = up > 0 ? snprintf(move, sizeof(move), "\x1b[%dA\r\x1b[J", up)
                 : snprintf(move, sizeof(move), "\r\x1b[J");
  if (write(STDOUT_FILENO, move, n) < 0) {}

  const char *fresh = prompt_renderer();
  char *copy = strdup(fresh ? fresh : *full_prompt);
  if (copy != NULL) {
    free(owned_prompt);
    owned_prompt = copy;
    *full_prompt = owned_prompt;
  }
  if (right_renderer != NULL) lineedit_set_right_prompt(right_renderer());

  // Skip the leading newline: the blank row above is still there.
  const char *head = *full_prompt;
  if (*head == '\n') head++;
  const char *last_newline = strrchr(head, '\n');
  *prompt = last_newline ? last_newline + 1 : head;
  cursor_row = 0;
  if (*prompt > head) {
    if (write(STDOUT_FILENO, head, *prompt - head) < 0) {}
  }
  refresh_line_with(*prompt, line, suggestion);
}

static char *read_line(const char *full_prompt, const char *initial);

char *lineedit_read(const char *full_prompt) {
  return lineedit_read_initial(full_prompt, "");
}

char *lineedit_read_initial(const char *full_prompt, const char *initial) {
  return read_line(full_prompt, initial);
}

char *lineedit_read_prompt(const char *(*render)(void), const char *(*render_right)(void)) {
  watch_resizes();
  resized = 0;
  const char *first = render();
  if (render_right != NULL) lineedit_set_right_prompt(render_right());
  free(owned_prompt);
  owned_prompt = strdup(first ? first : "$ ");
  if (owned_prompt == NULL) return read_line(first ? first : "$ ", "");

  prompt_renderer = render;
  right_renderer = render_right;
  char *result = read_line(owned_prompt, "");
  prompt_renderer = NULL;
  right_renderer = NULL;
  free(owned_prompt);
  owned_prompt = NULL;
  return result;
}

static char *read_line(const char *full_prompt, const char *initial) {
  const char *last_newline = strrchr(full_prompt, '\n');
  const char *prompt = last_newline ? last_newline + 1 : full_prompt;
  EditBuffer line = { NULL, 0, 0, 0 };
  editbuf_reserve(&line, 0);
  line.data[0] = '\0';
  editbuf_insert(&line, initial);

  // Browsing history: index into history, or history_count for the line
  // being typed. `draft` keeps that line while browsing.
  int history_index = history_count;
  char *draft = NULL;
  // Up arrow with text typed searches history for that text.
  char *search = NULL;

  if (lineedit_raw_on() != 0) {
    // Not a usable terminal after all; fall back to plain reading.
    free(line.data);
    fputs(full_prompt, stdout);
    fflush(stdout);
    char *fallback = NULL;
    size_t fallback_size = 0;
    if (getline(&fallback, &fallback_size, stdin) == -1) {
      free(fallback);
      return NULL;
    }
    fallback[strcspn(fallback, "\n")] = '\0';
    return fallback;
  }

  draw_prompt_head(full_prompt, prompt);
  refresh_line(prompt, &line);

  int preview_pending = 0;
  below_off = 0;
  cursor_row = 0;
  preview_clear();

  ghost_clear();
  menu_close();
  int ghost_pending = 0;

  while (1) {
    // After a short pause in typing, work out the grey suggestion.
    if (ghost_pending) {
      struct pollfd poller = { STDIN_FILENO, POLLIN, 0 };
      if (poll(&poller, 1, 40) == 0) {
        ghost_pending = 0;
        if (ghost_wanted(&line)) {
          ghost_update(&line);
          refresh_line_with(prompt, &line, suggestion_for(&line));
        }
      }
    }
    // After a pause in typing, refresh the live preview.
    if (preview_pending) {
      struct pollfd poller = { STDIN_FILENO, POLLIN, 0 };
      if (poll(&poller, 1, live_delay_ms()) == 0) {
        preview_update(&line);
        preview_pending = 0;
        refresh_line_with(prompt, &line, suggestion_for(&line));
      }
    }
    if (!wait_for_key()) {
      redraw_after_resize(&full_prompt, &prompt, &line, suggestion_for(&line));
      continue;
    }
    int key = read_key();
    if (key == -2) {
      // Input closed underneath us: treat it like Ctrl+D.
      menu_close();
      lineedit_raw_off();
      free(line.data);
      free(draft);
      free(search);
      return NULL;
    }
    KeyAction action = keys_action(key);

    // With the Tab menu open, movement keys move through it.
    if (menu_open) {
      int handled = 1;
      switch (action) {
        case ACT_COMPLETE: menu_move(&line, 1); break;
        case ACT_COMPLETE_PREVIOUS: menu_move(&line, -1); break;
        case ACT_FORWARD_CHAR: menu_move(&line, 1); break;
        case ACT_BACKWARD_CHAR: menu_move(&line, -1); break;
        case ACT_HISTORY_NEXT: menu_move(&line, menu_columns); break;
        case ACT_HISTORY_PREVIOUS: menu_move(&line, -menu_columns); break;
        case ACT_ACCEPT_SUGGESTION: menu_accept(&line); break;
        case ACT_CANCEL: menu_cancel(&line); break;
        case ACT_ACCEPT_LINE:
          if (menu_selected >= 0) menu_accept(&line);
          else handled = 0;
          break;
        default: handled = 0; break;
      }
      if (handled) {
        refresh_line_with(prompt, &line, suggestion_for(&line));
        continue;
      }
      if (action != ACT_SELF_INSERT && action != ACT_BACKWARD_DELETE_CHAR) {
        // Anything else: keep the line as it is and carry on.
        menu_close();
      }
    }

    if (action == ACT_ACCEPT_LINE) {
      menu_close();
      expand_abbreviation(&line);
      // The hint and preview go away before the command runs.
      below_off = 1;
      refresh_line(prompt, &line);
      preview_clear();
      break;
    }

    // Any key other than up/down ends a history search.
    if (action != ACT_HISTORY_PREVIOUS && action != ACT_HISTORY_NEXT) {
      free(search);
      search = NULL;
    }

    switch (action) {
      case ACT_CANCEL_LINE:
        // Abandon the line, like bash.
        below_off = 1;
        line.cursor = line.length;
        refresh_line(prompt, &line);
        below_off = 0;
        preview_clear();
        cursor_row = 0;
        if (write(STDOUT_FILENO, "^C\r\n", 4) < 0) {}
        draw_prompt_head(full_prompt, prompt);
        line.length = 0;
        line.cursor = 0;
        line.data[0] = '\0';
        history_index = history_count;
        break;

      case ACT_DELETE_OR_EXIT:
        if (line.length == 0) {
          preview_clear();
          lineedit_raw_off();
          free(line.data);
          free(draft);
          return NULL;
        }
        /* fall through */
      case ACT_DELETE_CHAR:
        if (line.cursor < line.length) {
          size_t next = next_char(&line, line.cursor);
          size_t count = next - line.cursor;
          line.cursor = next;
          editbuf_delete_before(&line, count);
        }
        break;

      case ACT_BACKWARD_DELETE_CHAR:
        if (line.cursor > 0) {
          editbuf_delete_before(&line, line.cursor - previous_char(&line, line.cursor));
        }
        if (menu_open) menu_refilter(&line);
        break;

      case ACT_BEGINNING_OF_LINE:
        line.cursor = 0;
        break;

      case ACT_END_OF_LINE:
        if (line.cursor == line.length && suggestion_for(&line)) {
          editbuf_insert(&line, suggestion_for(&line));
        }
        line.cursor = line.length;
        break;

      case ACT_BACKWARD_CHAR:
        line.cursor = previous_char(&line, line.cursor);
        break;

      case ACT_FORWARD_CHAR:
        // At the end of the line, Right accepts the grey suggestion.
        if (line.cursor == line.length && suggestion_for(&line)) {
          editbuf_insert(&line, suggestion_for(&line));
        }
        line.cursor = next_char(&line, line.cursor);
        break;

      case ACT_KILL_LINE:
        line.length = line.cursor;
        line.data[line.length] = '\0';
        break;

      case ACT_BACKWARD_KILL_LINE:
        editbuf_delete_before(&line, line.cursor);
        break;

      case ACT_BACKWARD_KILL_WORD:
        editbuf_delete_before(&line, line.cursor - word_start_before(&line, line.cursor));
        break;

      case ACT_KILL_WORD: {
        size_t end_at = word_end_after(&line, line.cursor);
        size_t count = end_at - line.cursor;
        line.cursor = end_at;
        editbuf_delete_before(&line, count);
        break;
      }

      case ACT_CLEAR_SCREEN:
        if (write(STDOUT_FILENO, "\x1b[H\x1b[2J", 7) < 0) {}
        cursor_row = 0;
        draw_prompt_head(full_prompt, prompt);
        break;

      case ACT_COMPLETE:
        complete_word(&line, 0);
        break;

      case ACT_COMPLETE_PREVIOUS:
        break;

      case ACT_ACCEPT_SUGGESTION:
        // Shift+Tab: the grey suggestion, or else the best completion.
        if (line.cursor == line.length && suggestion_for(&line)) {
          editbuf_insert(&line, suggestion_for(&line));
        }
        else {
          complete_word(&line, 1);
        }
        break;

      case ACT_ACCEPT_SUGGESTION_WORD:
      case ACT_FORWARD_WORD:
        if (line.cursor == line.length && suggestion_for(&line)) {
          // Accept one more word of the suggestion.
          const char *rest = suggestion_for(&line);
          size_t take = 0;
          while (rest[take] == ' ') take++;
          while (rest[take] && rest[take] != ' ' && rest[take] != '/') take++;
          if (rest[take] == '/') take++;
          char *word = strndup(rest, take);
          editbuf_insert(&line, word);
          free(word);
        }
        else {
          line.cursor = word_end_after(&line, line.cursor);
        }
        break;

      case ACT_FZF_COMPLETE:
        // The old way: fzf over everything.
        if (!fzf_on_tab(&line)) {
          complete_word(&line, 0);
        }
        break;

      case ACT_HISTORY_SEARCH:
        fzf_on_history(&line);
        break;

      case ACT_NEXTD_OR_FORWARD_WORD:
        if (line.length == 0) {
          // On an empty line: forward in folder history (like fish).
          free(draft);
          free(search);
          if (write(STDOUT_FILENO, "\r\n", 2) < 0) {}
          lineedit_raw_off();
          free(line.data);
          return strdup(" nextd");
        }
        line.cursor = word_end_after(&line, line.cursor);
        break;

      case ACT_PREVD_OR_BACKWARD_WORD:
        if (line.length == 0) {
          free(draft);
          free(search);
          if (write(STDOUT_FILENO, "\r\n", 2) < 0) {}
          lineedit_raw_off();
          free(line.data);
          return strdup(" prevd");
        }
        /* fall through */
      case ACT_BACKWARD_WORD:
        line.cursor = word_start_before(&line, line.cursor);
        break;

      case ACT_INSERT_LAST_ARGUMENT:
        insert_last_argument(&line);
        break;

      case ACT_HISTORY_PREVIOUS: {
        if (history_index == history_count) {
          free(draft);
          draft = strdup(line.data);
          free(search);
          search = line.length > 0 ? strdup(line.data) : NULL;
        }
        // Older entries containing what was typed (skipping repeats).
        int found = history_index - 1;
        while (found >= 0 && (!history_matches(found, search) ||
               strcmp(history[found], line.data) == 0)) {
          found--;
        }
        if (found >= 0) {
          history_index = found;
          editbuf_set(&line, history[history_index]);
        }
        break;
      }

      case ACT_HISTORY_NEXT: {
        int found = history_index + 1;
        while (found < history_count && (!history_matches(found, search) ||
               strcmp(history[found], line.data) == 0)) {
          found++;
        }
        if (found < history_count) {
          history_index = found;
          editbuf_set(&line, history[history_index]);
        }
        else if (history_index < history_count) {
          history_index = history_count;
          editbuf_set(&line, draft != NULL ? draft : "");
        }
        break;
      }

      case ACT_SELF_INSERT:
        if (key == ' ') {
          if (menu_open) menu_close();
          expand_abbreviation(&line);
          // Space right after a command like `cd` or `nvim` can open a
          // picker (PICK_ON_SPACE); otherwise a plain space. Not while
          // pasting or typing ahead.
          if (line.cursor != line.length || input_pending() || !fzf_on_space(&line)) {
            editbuf_insert(&line, " ");
          }
        }
        else if (key >= 32 && key < 256) {
          char text[2] = { (char)key, '\0' };
          editbuf_insert(&line, text);
          // Narrow the menu once a whole character is in (not halfway
          // through a UTF-8 sequence, not while pasting).
          if (menu_open && (key < 0x80 || (key & 0xC0) == 0x80) && !input_pending()) {
            menu_refilter(&line);
          }
          else if (menu_open && input_pending()) {
            menu_close();
          }
        }
        break;

      case ACT_CANCEL:
      case ACT_NONE:
      default:
        break;
    }

    preview_pending = preview_wanted(&line);
    ghost_pending = ghost_wanted(&line) && !input_pending();
    refresh_line_with(prompt, &line, suggestion_for(&line));
  }

  // Leave the cursor after the last row of the input.
  {
    int last_row = last_end_row;
    if (last_row > cursor_row) {
      char move[32];
      int n = snprintf(move, sizeof(move), "\x1b[%dB", last_row - cursor_row);
      if (write(STDOUT_FILENO, move, n) < 0) {}
    }
  }
  // A line that exactly filled its last row already moved down.
  if (cursor_row > last_end_row) {
    if (write(STDOUT_FILENO, "\r", 1) < 0) {}
  }
  else if (write(STDOUT_FILENO, "\r\n", 2) < 0) {}
  cursor_row = 0;
  below_off = 0;
  // The right prompt belongs to this line only (not to "..." continuations).
  right_prompt[0] = '\0';
  free(search);
  lineedit_raw_off();
  free(draft);
  return line.data;
}
