#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <unistd.h>
#include <dirent.h>
#include <limits.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <time.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include "complete.h"
#include "builtins.h"
#include "fzf.h"
#include "parser.h"
#include "script.h"
#include "util.h"

// More than this and the list is only a start: typing narrows it.
#define MAX_KEPT 20000

// ---------------------------------------------------------------------------
// Matching: how close a candidate is to what was typed
// ---------------------------------------------------------------------------

// 0 starts with the word, 1 starts with it ignoring case, 2 contains it,
// 3 has its letters in order (fuzzy), -1 not at all.
static int match_rank(const char *candidate, const char *word) {
  size_t length = strlen(word);
  if (length == 0 || strncmp(candidate, word, length) == 0) return 0;
  if (strncasecmp(candidate, word, length) == 0) return 1;
  if (strcasestr(candidate, word) != NULL) return 2;
  const char *at = candidate;
  for (const char *w = word;*w;w++) {
    while (*at && tolower((unsigned char)*at) != tolower((unsigned char)*w)) at++;
    if (!*at) return -1;
    at++;
  }
  return 3;
}

// Ranks `text` against `word`. Paths compare their last part only, and
// only within the folder being typed.
static int rank_against(const char *text, const char *word) {
  const char *slash = strrchr(word, '/');
  if (slash == NULL) return match_rank(text, word);
  size_t folder = slash - word + 1;
  if (strncmp(text, word, folder) != 0) return -1;
  return match_rank(text + folder, word + folder);
}

static void set_add(CompletionSet *set, const char *text, const char *description, int is_dir, int rank) {
  if (rank < 0 || text[0] == '\0' || set->count >= MAX_KEPT) return;
  if (set->count == set->capacity) {
    int capacity = set->capacity ? set->capacity * 2 : 64;
    Completion *grown = realloc(set->items, capacity * sizeof(Completion));
    if (grown == NULL) return;
    set->items = grown;
    set->capacity = capacity;
  }
  Completion *item = &set->items[set->count];
  item->text = strdup(text);
  item->description = strdup(description ? description : "");
  if (item->text == NULL || item->description == NULL) {
    free(item->text);
    free(item->description);
    return;
  }
  item->is_dir = is_dir;
  item->rank = rank;
  set->count++;
}

void complete_free(CompletionSet *set) {
  for (int i = 0;i < set->count;i++) {
    free(set->items[i].text);
    free(set->items[i].description);
  }
  free(set->items);
  free(set->word);
  memset(set, 0, sizeof(*set));
}

static int compare_completions(const void *a, const void *b) {
  const Completion *x = a, *y = b;
  if (x->rank != y->rank) return x->rank - y->rank;
  return strcmp(x->text, y->text);
}

// Keeps the best tier (exact and case-blind starts count as one), sorted,
// each text once (the first, which may carry a description, wins).
static void set_finish(CompletionSet *set) {
  int best = 99;
  for (int i = 0;i < set->count;i++) if (set->items[i].rank < best) best = set->items[i].rank;
  int keep_up_to = best <= 1 ? 1 : best;
  for (int i = 0;i < set->count;i++) {
    if (set->items[i].rank > keep_up_to) {
      free(set->items[i].text);
      free(set->items[i].description);
      set->items[i].text = NULL;
    }
  }
  int kept = 0;
  for (int i = 0;i < set->count;i++) {
    if (set->items[i].text != NULL) set->items[kept++] = set->items[i];
  }
  set->count = kept;
  // Among duplicates the survivor takes any description the others had.
  qsort(set->items, set->count, sizeof(Completion), compare_completions);
  kept = 0;
  for (int i = 0;i < set->count;i++) {
    if (kept > 0 && strcmp(set->items[kept - 1].text, set->items[i].text) == 0) {
      Completion *survivor = &set->items[kept - 1];
      if (survivor->description[0] == '\0' && set->items[i].description[0] != '\0') {
        free(survivor->description);
        survivor->description = set->items[i].description;
        set->items[i].description = NULL;
      }
      survivor->is_dir |= set->items[i].is_dir;
      free(set->items[i].text);
      free(set->items[i].description);
      continue;
    }
    set->items[kept++] = set->items[i];
  }
  set->count = kept;
}

// ---------------------------------------------------------------------------
// Sources
// ---------------------------------------------------------------------------

static void collect_commands(CompletionSet *set, const char *word) {
  for (int i = 0;builtin_name_at(i) != NULL;i++) {
    set_add(set, builtin_name_at(i), "", 0, match_rank(builtin_name_at(i), word));
  }
  ArgList functions;
  arglist_init(&functions);
  script_function_names(&functions);
  for (int i = 0;i < functions.count;i++) {
    set_add(set, functions.items[i], "", 0, match_rank(functions.items[i], word));
  }
  arglist_free(&functions);

  const char *path = getenv("PATH");
  char *copy = path ? strdup(path) : NULL;
  if (copy == NULL) return;
  for (char *dir = strtok(copy, ":");dir != NULL;dir = strtok(NULL, ":")) {
    DIR *listing = opendir(dir);
    if (listing == NULL) continue;
    struct dirent *entry;
    while ((entry = readdir(listing)) != NULL) {
      if (entry->d_name[0] == '.') continue;
      int rank = match_rank(entry->d_name, word);
      if (rank < 0) continue;
      char full[PATH_MAX];
      snprintf(full, sizeof(full), "%s/%s", dir, entry->d_name);
      if (access(full, X_OK) == 0) set_add(set, entry->d_name, "", 0, rank);
    }
    closedir(listing);
  }
  free(copy);
}

// ~/x -> $HOME/x, into `out`.
static void expand_tilde(const char *path, char *out, size_t size) {
  const char *home = getenv("HOME");
  if (path[0] == '~' && (path[1] == '/' || path[1] == '\0') && home != NULL) {
    snprintf(out, size, "%s%s", home, path + 1);
  }
  else {
    snprintf(out, size, "%s", path);
  }
}

static int is_directory(const char *path) {
  char real[PATH_MAX];
  expand_tilde(path, real, sizeof(real));
  struct stat info;
  return stat(real, &info) == 0 && S_ISDIR(info.st_mode);
}

// What is in the folder being typed ("src/ma" lists src/), closest first.
// `only_dirs` for cd; `executables` keeps programs and folders.
static void collect_paths(CompletionSet *set, const char *word, int only_dirs, int executables) {
  const char *slash = strrchr(word, '/');
  char shown_dir[PATH_MAX] = "";
  char real_dir[PATH_MAX] = ".";
  const char *prefix = word;
  if (slash != NULL) {
    snprintf(shown_dir, sizeof(shown_dir), "%.*s", (int)(slash - word + 1), word);
    prefix = slash + 1;
    expand_tilde(shown_dir, real_dir, sizeof(real_dir));
  }
  DIR *listing = opendir(real_dir);
  if (listing == NULL) return;
  struct dirent *entry;
  while ((entry = readdir(listing)) != NULL) {
    const char *name = entry->d_name;
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) continue;
    // Hidden files only when asked for with a leading dot.
    if (name[0] == '.' && prefix[0] != '.') continue;
    int rank = match_rank(name, prefix);
    if (rank < 0) continue;
    char full[PATH_MAX * 2];
    snprintf(full, sizeof(full), "%s/%s", real_dir, name);
    struct stat info;
    int is_dir = stat(full, &info) == 0 && S_ISDIR(info.st_mode);
    if (only_dirs && !is_dir) continue;
    if (executables && !is_dir && access(full, X_OK) != 0) continue;
    char candidate[PATH_MAX * 2];
    snprintf(candidate, sizeof(candidate), "%s%s", shown_dir, name);
    set_add(set, candidate, "", is_dir, rank);
  }
  closedir(listing);
}

// Package and service lists take a moment to produce: keep the last few
// for half a minute (Tab, then typing to narrow, asks again and again).
#define LIST_CACHE 4
static struct {
  char *source;
  char *output;
  time_t made;
} list_cache[LIST_CACHE];
static int list_cache_next = 0;

// The output of `source`: cached, or run now unless `quick` (then NULL).
// Fixed lists (printf ...) are always quick.
static const char *list_output(const char *source, int quick) {
  time_t now = time(NULL);
  for (int i = 0;i < LIST_CACHE;i++) {
    if (list_cache[i].source && strcmp(list_cache[i].source, source) == 0 && now - list_cache[i].made < 30) {
      return list_cache[i].output;
    }
  }
  if (quick && strncmp(source, "printf ", 7) != 0) return NULL;
  FILE *list = popen(source, "r");
  if (list == NULL) return NULL;
  char *output = NULL;
  size_t used = 0, capacity = 0;
  char chunk[65536];
  size_t got;
  while ((got = fread(chunk, 1, sizeof(chunk), list)) > 0) {
    if (used + got + 1 > capacity) {
      capacity = (used + got + 1) * 2;
      char *grown = realloc(output, capacity);
      if (grown == NULL) break;
      output = grown;
    }
    memcpy(output + used, chunk, got);
    used += got;
  }
  pclose(list);
  if (output == NULL) output = strdup("");
  else output[used] = '\0';
  int slot = list_cache_next;
  list_cache_next = (list_cache_next + 1) % LIST_CACHE;
  free(list_cache[slot].source);
  free(list_cache[slot].output);
  list_cache[slot].source = strdup(source);
  list_cache[slot].output = output;
  list_cache[slot].made = now;
  return output;
}

// "name<TAB>details" lines from a package / service list command.
static void collect_list(CompletionSet *set, const char *source, const char *word, int quick) {
  const char *output = list_output(source, quick);
  if (output == NULL) return;
  int best = 99;
  char line[1024];
  for (const char *at = output;*at;) {
    size_t length = strcspn(at, "\n");
    snprintf(line, sizeof(line), "%.*s", (int)(length < sizeof(line) - 1 ? length : sizeof(line) - 1), at);
    at += length;
    if (*at == '\n') at++;
    char *tab = strchr(line, '\t');
    if (tab != NULL) *tab = '\0';
    int rank = match_rank(line, word);
    // Fuzzy matches only matter while nothing closer turned up.
    if (rank < 0 || rank > (best <= 1 ? 1 : best)) continue;
    if (rank < best) best = rank;
    const char *details = tab ? tab + 1 : "";
    while (*details == ' ') details++;
    set_add(set, line, details, 0, rank);
  }
}

// ---------------------------------------------------------------------------
// bash-completion: subcommands and arguments for nearly every command
// ---------------------------------------------------------------------------

#define BASH_COMPLETION "/usr/share/bash-completion/bash_completion"

// Runs the command's bash completion for the word list (the last one is
// the word being completed) and prints COMPREPLY, one per line. Exits 2
// when the command has no bash completion.
static const char *bridge_script =
  "source " BASH_COMPLETION " >/dev/null 2>&1 || exit 3\n"
  "cword=$1; shift\n"
  "COMP_WORDS=(\"$@\"); COMP_CWORD=$cword\n"
  "COMP_LINE=\"$*\"; COMP_POINT=${#COMP_LINE}; COMP_TYPE=9; COMP_KEY=9\n"
  "cmd=${1##*/}\n"
  "__load_completion \"$cmd\" >/dev/null 2>&1 || _comp_load \"$cmd\" >/dev/null 2>&1\n"
  "spec=$(complete -p \"$cmd\" 2>/dev/null) || exit 2\n"
  "cur=${COMP_WORDS[cword]}; prev=${COMP_WORDS[cword-1]}\n"
  "if [[ $spec =~ \\ -F\\ ([^ ]+) ]]; then\n"
  "  \"${BASH_REMATCH[1]}\" \"$cmd\" \"$cur\" \"$prev\" >/dev/null 2>&1\n"
  "else\n"
  "  opts=${spec#complete }; opts=${opts% *}\n"
  "  mapfile -t COMPREPLY < <(eval \"compgen $opts -- \\\"\\$cur\\\"\" 2>/dev/null)\n"
  "fi\n"
  "printf '%s\\n' \"${COMPREPLY[@]}\"\n";

static int bridge_available(void) {
  static int known = -1;
  if (known < 0) {
    char found[PATH_MAX];
    known = access(BASH_COMPLETION, R_OK) == 0 && path_lookup("bash", found, sizeof(found));
  }
  return known;
}

// Asks bash. Returns how many it offered, or -1 when the command has no
// bash completion (or bash isn't there / took too long).
static int collect_bash(CompletionSet *set, ArgList *words, const char *cur, const char *word,
                        ArgList *option_names, ArgList *option_descriptions) {
  if (!bridge_available() || words->count == 0) return -1;

  int pipe_fds[2];
  if (pipe(pipe_fds) != 0) return -1;
  pid_t child = fork();
  if (child < 0) {
    close(pipe_fds[0]);
    close(pipe_fds[1]);
    return -1;
  }
  if (child == 0) {
    int null = open("/dev/null", O_RDWR);
    dup2(null, STDIN_FILENO);
    dup2(pipe_fds[1], STDOUT_FILENO);
    dup2(null, STDERR_FILENO);
    close(pipe_fds[0]);
    close(pipe_fds[1]);
    // Its own process group: a terminal key never reaches it.
    setpgid(0, 0);
    signal(SIGINT, SIG_DFL);
    signal(SIGQUIT, SIG_DFL);
    signal(SIGTSTP, SIG_DFL);
    signal(SIGTTOU, SIG_DFL);
    signal(SIGTTIN, SIG_DFL);
    char index[16];
    snprintf(index, sizeof(index), "%d", words->count);
    char **argv = calloc(words->count + 8, sizeof(char *));
    int n = 0;
    argv[n++] = "bash";
    argv[n++] = "--norc";
    argv[n++] = "--noprofile";
    argv[n++] = "-c";
    argv[n++] = (char *)bridge_script;
    argv[n++] = "tarsh-complete";
    argv[n++] = index;
    for (int i = 0;i < words->count;i++) argv[n++] = words->items[i];
    argv[n++] = (char *)cur;
    argv[n] = NULL;
    execvp("bash", argv);
    _exit(127);
  }
  close(pipe_fds[1]);

  // Collect its answer, giving up after a second and a half.
  char *output = NULL;
  size_t used = 0, capacity = 0;
  struct timespec start;
  clock_gettime(CLOCK_MONOTONIC, &start);
  int timed_out = 0;
  while (1) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    long elapsed = (now.tv_sec - start.tv_sec) * 1000 + (now.tv_nsec - start.tv_nsec) / 1000000;
    if (elapsed > 1500) {
      timed_out = 1;
      break;
    }
    struct pollfd poller = { pipe_fds[0], POLLIN, 0 };
    if (poll(&poller, 1, (int)(1500 - elapsed)) <= 0) continue;
    if (used + 4096 + 1 > capacity) {
      capacity = capacity ? capacity * 2 : 8192;
      char *grown = realloc(output, capacity);
      if (grown == NULL) break;
      output = grown;
    }
    ssize_t got = read(pipe_fds[0], output + used, capacity - used - 1);
    if (got <= 0) break;
    used += got;
  }
  close(pipe_fds[0]);
  if (timed_out) kill(child, SIGKILL);
  int status = 0;
  waitpid(child, &status, 0);
  if (timed_out || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
    free(output);
    return -1;
  }

  int offered = 0;
  int wants_hidden = 0;
  {
    const char *slash = strrchr(word, '/');
    wants_hidden = (slash ? slash[1] : word[0]) == '.';
  }
  for (char *line = output, *next;line != NULL && line < output + used;line = next) {
    next = memchr(line, '\n', output + used - line);
    if (next != NULL) *next++ = '\0';
    else output[used] = '\0';
    // git and others add a trailing space to finished words.
    size_t length = strlen(line);
    while (length > 0 && (line[length - 1] == ' ' || line[length - 1] == '\r')) line[--length] = '\0';
    if (length == 0) continue;
    offered++;
    const char *last = strrchr(line, '/');
    const char *base = (last && last[1]) ? last + 1 : line;
    if (base[0] == '.' && !wants_hidden && line[0] != '-' && strcmp(base, ".") && strcmp(base, "..")) {
      continue;
    }
    const char *description = "";
    if (option_names != NULL && line[0] == '-') {
      for (int i = 0;i < option_names->count;i++) {
        if (strcmp(option_names->items[i], line) == 0) {
          description = option_descriptions->items[i];
          break;
        }
      }
    }
    int is_dir = line[0] != '-' && is_directory(line);
    if (is_dir && line[length - 1] == '/') line[--length] = '\0';
    set_add(set, line, description, is_dir, rank_against(line, word));
  }
  free(output);
  return offered;
}

// ---------------------------------------------------------------------------
// Putting it together
// ---------------------------------------------------------------------------

// Undoes backslash escapes in what the user typed so far.
static char *unescape_word(const char *word, size_t length) {
  char *out = malloc(length + 1);
  if (out == NULL) return NULL;
  size_t used = 0;
  for (size_t i = 0;i < length;i++) {
    if (word[i] == '\\' && i + 1 < length) i++;
    out[used++] = word[i];
  }
  out[used] = '\0';
  return out;
}

char *complete_escape(const char *word) {
  char *out = malloc(strlen(word) * 2 + 1);
  if (out == NULL) return NULL;
  char *cursor = out;
  for (const char *c = word;*c != '\0';c++) {
    if (strchr(" \t'\"\\$`&|;<>()*?[]!#{}", *c) != NULL && !(c == word && *c == '~')) {
      *cursor++ = '\\';
    }
    *cursor++ = *c;
  }
  *cursor = '\0';
  return out;
}

static int escaped_at(const char *text, size_t at) {
  int backslashes = 0;
  while (at > 0 && text[at - 1] == '\\') {
    backslashes++;
    at--;
  }
  return backslashes % 2;
}

static int is_wrapper(const char *word) {
  return !strcmp(word, "sudo") || !strcmp(word, "doas") || !strcmp(word, "run0") ||
         !strcmp(word, "env") || !strcmp(word, "nohup") || !strcmp(word, "time") ||
         !strcmp(word, "exec") || !strcmp(word, "command") || !strcmp(word, "builtin");
}

int complete_collect(const EditBuffer *line, CompletionSet *set, int quick) {
  memset(set, 0, sizeof(*set));
  const char *data = line->data;

  // The word being completed: back from the cursor to an unescaped space
  // or a command separator.
  size_t start = line->cursor;
  while (start > 0) {
    char c = data[start - 1];
    if ((c == ' ' || strchr("|;&(<>", c) != NULL) && !escaped_at(data, start - 1)) break;
    start--;
  }
  set->word_start = start;
  set->word = unescape_word(data + start, line->cursor - start);
  if (set->word == NULL) return 0;
  const char *word = set->word;

  // The command it belongs to starts after the last separator.
  size_t segment = start;
  while (segment > 0) {
    char c = data[segment - 1];
    if (strchr("|;&(", c) != NULL && !escaped_at(data, segment - 1)) break;
    segment--;
  }
  char *before = strndup(data + segment, start - segment);
  ArgList words;
  arglist_init(&words);
  if (before != NULL && parser_split_words(before, &words) < 0) {
    // Inside an open quote: nothing sensible to offer.
    free(before);
    arglist_free(&words);
    return 0;
  }
  free(before);

  // Past sudo / env and their options, the real command.
  int first = 0;
  while (first < words.count && (is_wrapper(words.items[first]) ||
         (first > 0 && words.items[first][0] == '-') || strchr(words.items[first], '=') != NULL)) {
    first++;
  }

  if (words.count == 0 || first >= words.count) {
    if (strchr(word, '/') != NULL || word[0] == '.' || word[0] == '~') {
      collect_paths(set, word, 0, 1);
    }
    else {
      collect_commands(set, word);
    }
    arglist_free(&words);
    set_finish(set);
    return set->count;
  }

  const char *command = words.items[first];
  const char *slash = strrchr(command, '/');
  const char *command_name = slash ? slash + 1 : command;
  int is_option_word = word[0] == '-';

  // Package managers and systemctl: the real lists.
  if (!is_option_word) {
    const char *source = fzf_list_source(&words);
    if (source != NULL) {
      collect_list(set, source, word, quick);
      arglist_free(&words);
      set_finish(set);
      return set->count;
    }
  }

  // The command's documented options, for descriptions (and as the list
  // when bash has nothing better).
  ArgList *option_names = NULL, *option_descriptions = NULL;
  int option_count = 0;
  if (is_option_word && !quick) {
    option_count = complete_options(command_name, &option_names, &option_descriptions);
  }

  // Ask bash for the word as typed; when nothing fits, ask for the whole
  // folder (or every option) so the closest matches can be offered.
  ArgList from_command;
  arglist_init(&from_command);
  for (int i = first;i < words.count;i++) arglist_append(&from_command, words.items[i]);
  int offered = collect_bash(set, &from_command, word, word, option_names, option_descriptions);
  if (offered == 0 && word[0] != '\0' && !quick && strchr(word, '=') == NULL) {
    char cur[PATH_MAX];
    if (is_option_word) {
      snprintf(cur, sizeof(cur), "%s", word[1] == '-' ? "--" : "-");
    }
    else {
      const char *last = strrchr(word, '/');
      snprintf(cur, sizeof(cur), "%.*s", last ? (int)(last - word + 1) : 0, word);
    }
    if (strcmp(cur, word) != 0) {
      offered = collect_bash(set, &from_command, cur, word, option_names, option_descriptions);
    }
  }
  arglist_free(&from_command);

  if (is_option_word) {
    int bash_options = 0;
    for (int i = 0;i < set->count;i++) if (set->items[i].text[0] == '-') bash_options++;
    if (bash_options == 0) {
      for (int i = 0;i < option_count;i++) {
        set_add(set, option_names->items[i], option_descriptions->items[i], 0,
                match_rank(option_names->items[i], word));
      }
    }
  }
  else if (offered <= 0) {
    // No bash completion (or nothing from it): files in the folder typed.
    collect_paths(set, word, strcmp(command_name, "cd") == 0 || strcmp(command_name, "z") == 0 ||
                  strcmp(command_name, "pushd") == 0 || strcmp(command_name, "rmdir") == 0, 0);
  }
  arglist_free(&words);
  set_finish(set);
  return set->count;
}

// ---------------------------------------------------------------------------
// Options with descriptions, from the man page (or --help for system tools)
// ---------------------------------------------------------------------------

#define OPTION_CACHE 16

typedef struct {
  char command[64];
  ArgList names;
  ArgList descriptions;
}OptionSet;

static OptionSet option_cache[OPTION_CACHE];
static int option_cache_next = 0;

static char *trim_copy(const char *text, size_t length) {
  while (length > 0 && (*text == ' ' || *text == '\t')) { text++; length--; }
  while (length > 0 && (text[length - 1] == ' ' || text[length - 1] == '\t' || text[length - 1] == '\n')) length--;
  return strndup(text, length);
}

static void add_option(OptionSet *set, const char *token, size_t length, const char *description) {
  // --color[=WHEN] -> --color ; --width=COLS -> --width=
  size_t cut = 0;
  int wants_value = 0;
  while (cut < length && !strchr("[=<, ", token[cut])) cut++;
  if (cut < length && token[cut] == '=') wants_value = 1;
  if (cut < 2) return;
  char option[128];
  snprintf(option, sizeof(option), "%.*s%s", (int)cut, token, wants_value ? "=" : "");
  for (int i = 0;i < set->names.count;i++) {
    if (strcmp(set->names.items[i], option) == 0) return;
  }
  arglist_append(&set->names, option);
  arglist_append(&set->descriptions, description);
}

static void parse_option_lines(FILE *source, OptionSet *set) {
  char *line = NULL;
  size_t size = 0;
  char *pending[8];
  int pending_count = 0;

  while (getline(&line, &size, source) != -1 && set->names.count < 300) {
    line[strcspn(line, "\n")] = '\0';
    // Strip man's overstrike bold/underline (x\bx).
    size_t used = 0;
    for (size_t i = 0;line[i];i++) {
      if (line[i + 1] == '\b' && line[i + 2]) { continue; }
      if (line[i] == '\b') continue;
      line[used++] = line[i];
    }
    line[used] = '\0';

    const char *text = line;
    while (*text == ' ' || *text == '\t') text++;

    // A description on the line after the option (man page style).
    if (pending_count > 0) {
      if (*text && *text != '-') {
        char *description = trim_copy(text, strlen(text));
        for (int i = 0;i < pending_count;i++) {
          add_option(set, pending[i], strlen(pending[i]), description);
          free(pending[i]);
        }
        free(description);
        pending_count = 0;
        continue;
      }
      if (*text == '-') {
        for (int i = 0;i < pending_count;i++) {
          add_option(set, pending[i], strlen(pending[i]), "");
          free(pending[i]);
        }
        pending_count = 0;
      }
    }
    if (*text != '-' || text[1] == '\0' || text[1] == ' ') continue;

    // Options run until two spaces (or a tab); the rest is the description.
    const char *gap = text;
    while (*gap && !(gap[0] == ' ' && gap[1] == ' ') && *gap != '\t') gap++;
    char *options = strndup(text, gap - text);
    char *description = trim_copy(gap, strlen(gap));

    char *cursor = options;
    while (*cursor) {
      while (*cursor == ' ' || *cursor == ',') cursor++;
      if (*cursor != '-') {
        while (*cursor && *cursor != ' ' && *cursor != ',') cursor++;
        continue;
      }
      size_t length = strcspn(cursor, " ,");
      if (description[0]) {
        add_option(set, cursor, length, description);
      }
      else if (pending_count < 8) {
        pending[pending_count++] = strndup(cursor, length);
      }
      cursor += length;
    }
    free(options);
    free(description);
  }
  for (int i = 0;i < pending_count;i++) {
    add_option(set, pending[i], strlen(pending[i]), "");
    free(pending[i]);
  }
  free(line);
}

int complete_options(const char *command, ArgList **names, ArgList **descriptions) {
  if (strlen(command) >= 64 || strchr(command, '/') != NULL || command[0] == '\0') {
    return 0;
  }
  for (int i = 0;i < OPTION_CACHE;i++) {
    if (strcmp(option_cache[i].command, command) == 0) {
      *names = &option_cache[i].names;
      *descriptions = &option_cache[i].descriptions;
      return option_cache[i].names.count;
    }
  }

  char resolved[PATH_MAX];
  if (!path_lookup(command, resolved, sizeof(resolved))) {
    return 0;
  }

  OptionSet *set = &option_cache[option_cache_next];
  option_cache_next = (option_cache_next + 1) % OPTION_CACHE;
  if (set->command[0]) {
    arglist_free(&set->names);
    arglist_free(&set->descriptions);
  }
  snprintf(set->command, sizeof(set->command), "%s", command);
  arglist_init(&set->names);
  arglist_init(&set->descriptions);

  char *quoted = shell_quote(command);
  char shell_command[512];
  char found[PATH_MAX];
  if (path_lookup("man", found, sizeof(found))) {
    snprintf(shell_command, sizeof(shell_command),
             "MANWIDTH=200 MAN_KEEP_FORMATTING=0 man %s 2>/dev/null", quoted);
    FILE *man = popen(shell_command, "r");
    if (man) {
      parse_option_lines(man, set);
      pclose(man);
    }
  }
  // No man page: GNU-style tools answer --help safely. Only ask programs
  // that came with the system.
  if (set->names.count == 0 &&
      (strncmp(resolved, "/usr/bin/", 9) == 0 || strncmp(resolved, "/bin/", 5) == 0)) {
    snprintf(shell_command, sizeof(shell_command), "%s%s --help 2>&1 </dev/null",
             path_lookup("timeout", found, sizeof(found)) ? "timeout 2 " : "", quoted);
    FILE *help = popen(shell_command, "r");
    if (help) {
      parse_option_lines(help, set);
      pclose(help);
    }
  }
  free(quoted);
  *names = &set->names;
  *descriptions = &set->descriptions;
  return set->names.count;
}

