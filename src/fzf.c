#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <dirent.h>
#include <limits.h>
#include <sys/stat.h>

#include "fzf.h"
#include "parser.h"
#include "util.h"
#include "builtins.h"
#include "complete.h"

typedef enum {
  PICK_DIRS,
  PICK_FILES,
  PICK_ANY
}PickKind;

// How a command wants its arguments picked. `max_args` is how many
// pickers open in a row (cp/mv pick a source, then a destination).
typedef struct {
  const char *name;
  PickKind first;
  PickKind rest;
  int max_args;
  int multi;
}PickerSpec;

static const PickerSpec known_specs[] = {
  { "cd",     PICK_DIRS,  PICK_DIRS, 1, 0 },
  { "pushd",  PICK_DIRS,  PICK_DIRS, 1, 0 },
  { "rmdir",  PICK_DIRS,  PICK_DIRS, 1, 1 },
  { "ls",     PICK_DIRS,  PICK_DIRS, 1, 0 },
  { "cp",     PICK_ANY,   PICK_DIRS, 2, 0 },
  { "mv",     PICK_ANY,   PICK_DIRS, 2, 0 },
  { "ln",     PICK_ANY,   PICK_DIRS, 2, 0 },
  { "rm",     PICK_ANY,   PICK_ANY,  1, 1 },
  { "nvim",   PICK_FILES, PICK_FILES, 1, 1 },
  { "vim",    PICK_FILES, PICK_FILES, 1, 1 },
  { "vi",     PICK_FILES, PICK_FILES, 1, 1 },
  { "nano",   PICK_FILES, PICK_FILES, 1, 1 },
  { "micro",  PICK_FILES, PICK_FILES, 1, 1 },
  { "hx",     PICK_FILES, PICK_FILES, 1, 1 },
  { "emacs",  PICK_FILES, PICK_FILES, 1, 1 },
  { "code",   PICK_ANY,   PICK_ANY,  1, 1 },
  { "cat",    PICK_FILES, PICK_FILES, 1, 1 },
  { "less",   PICK_FILES, PICK_FILES, 1, 0 },
  { "bat",    PICK_FILES, PICK_FILES, 1, 1 },
  { "source", PICK_FILES, PICK_FILES, 1, 0 },
  { "chmod",  PICK_ANY,   PICK_ANY,  1, 1 },
};

#define KNOWN_SPEC_COUNT (int)(sizeof(known_specs) / sizeof(known_specs[0]))

#define DEFAULT_COMMANDS "cd,cp,mv,rm,nvim,vim,nano,cat,less,code,source"
#define MAX_COMMANDS 64
#define COMMAND_NAME_MAX 32

static int enabled = 1;
// Space after cd/nvim/... opening a picker by itself; off so pickers only
// open on Tab and never get in the way of typing.
static int pick_on_space = 0;
static int available = -1;
static int missing_hint_shown = 0;
static char command_names[MAX_COMMANDS][COMMAND_NAME_MAX];
static int command_count = 0;

// Directories nobody wants to wade through in a picker.
#define PRUNE "\\( -name .git -o -name node_modules -o -name __pycache__ -o -name .cache \\) -prune -o"

static void set_commands(const char *list) {
  command_count = 0;
  const char *start = list;
  while (*start != '\0' && command_count < MAX_COMMANDS) {
    while (*start == ',' || *start == ' ') {
      start++;
    }
    size_t length = strcspn(start, ", ");
    if (length > 0 && length < COMMAND_NAME_MAX) {
      memcpy(command_names[command_count], start, length);
      command_names[command_count][length] = '\0';
      command_count++;
    }
    start += length;
  }
}

void fzf_setup(void) {
  enabled = 1;
  pick_on_space = 0;
  set_commands(DEFAULT_COMMANDS);
}

int fzf_configure(const char *key, const char *value) {
  if (strcmp(key, "FZF") == 0) {
    enabled = atoi(value) != 0;
  }
  else if (strcmp(key, "PICK_ON_SPACE") == 0) {
    pick_on_space = atoi(value) != 0;
  }
  else if (strcmp(key, "FZF_COMMANDS") == 0) {
    set_commands(value);
  }
  else {
    return 0;
  }
  return 1;
}

void fzf_write_defaults(FILE *file) {
  fprintf(file, "# fzf pickers (needs fzf installed): Ctrl+T opens one for what you're typing\n");
  fprintf(file, "# (searching everywhere), Ctrl+R for history. Tab has its own menu.\n");
  fprintf(file, "FZF=1\n");
  fprintf(file, "# 1: also open a picker on space after one of FZF_COMMANDS.\n");
  fprintf(file, "PICK_ON_SPACE=0\n");
  fprintf(file, "FZF_COMMANDS=%s\n", DEFAULT_COMMANDS);
}

static int fzf_installed(void) {
  if (available < 0) {
    char path[PATH_MAX];
    available = path_lookup("fzf", path, sizeof(path));
  }
  return available;
}

int fzf_enabled(void) {
  return enabled && fzf_installed();
}

// Tells the user once why the picker didn't open.
static void show_missing_hint(void) {
  if (missing_hint_shown || !enabled) {
    return;
  }
  missing_hint_shown = 1;
  const char *hint =
    "\r\n  (tip: install fzf to get a file picker here:"
    " sudo apt install fzf / sudo dnf install fzf / sudo pacman -S fzf)\r\n";
  if (write(STDOUT_FILENO, hint, strlen(hint)) < 0) {}
}

static const PickerSpec *spec_for(const char *command) {
  static PickerSpec fallback;

  int listed = 0;
  for (int i = 0;i < command_count;i++) {
    if (strcmp(command_names[i], command) == 0) {
      listed = 1;
      break;
    }
  }
  if (!listed) {
    return NULL;
  }

  for (int i = 0;i < KNOWN_SPEC_COUNT;i++) {
    if (strcmp(known_specs[i].name, command) == 0) {
      return &known_specs[i];
    }
  }

  // A command from FZF_COMMANDS that tarsh has no special rules for.
  fallback.name = command;
  fallback.first = PICK_ANY;
  fallback.rest = PICK_ANY;
  fallback.max_args = 1;
  fallback.multi = 1;
  return &fallback;
}

static const char *source_for(PickKind kind) {
  switch (kind) {
    case PICK_DIRS:
      // `..` and `~` first so going up or home is one keystroke away.
      return "{ printf '%s\\n' .. '~'; find . -mindepth 1 -maxdepth 8 " PRUNE
             " -type d -print 2>/dev/null | sed 's|^\\./||'; }";
    case PICK_FILES:
      return "find . -mindepth 1 -maxdepth 8 " PRUNE
             " \\( -type f -o -type l \\) -print 2>/dev/null | sed 's|^\\./||'";
    case PICK_ANY:
    default:
      return "find . -mindepth 1 -maxdepth 8 " PRUNE
             " -print 2>/dev/null | sed 's|^\\./||'";
  }
}

// Appends `text` to the malloc'd string *out.
static void append(char **out, size_t *length, const char *text) {
  size_t extra = strlen(text);
  char *grown = realloc(*out, *length + extra + 1);
  if (grown == NULL) {
    return;
  }
  memcpy(grown + *length, text, extra + 1);
  *out = grown;
  *length += extra;
}

static void append_quoted(char **out, size_t *length, const char *text) {
  char *quoted = shell_quote(text);
  if (quoted != NULL) {
    append(out, length, quoted);
    free(quoted);
  }
}

#define FILE_PREVIEW "if [ -d {} ]; then ls -Ap --color=always {}; " \
                     "else head -n 100 {}; fi 2>/dev/null"

// Runs `source | fzf ...` and returns the picked lines joined by spaces,
// each quoted for the command line, or NULL if nothing was picked.
// `preview` is a shell command for fzf's preview pane (NULL for none).
// With `first_field`, lines are "name<TAB>details" and only the name is kept.
static char *run_fzf_with(const char *source, const char *label, const char *query,
                          int multi, const char *preview, int keep_order, int first_field) {
  char *command = NULL;
  size_t length = 0;

  append(&command, &length, source);
  // fzf runs --preview through $SHELL; pin it to sh so a fish or zsh
  // SHELL can't break the preview command.
  append(&command, &length, " | SHELL=/bin/sh fzf --height=40% --reverse --border=rounded");
  append(&command, &length, " --prompt=");
  append_quoted(&command, &length, label);
  append(&command, &length, " --header=");
  append_quoted(&command, &length, multi ?
                "Enter: pick   Tab: select several   Esc: type it yourself" :
                "Enter: pick   Esc: type it yourself");
  if (query != NULL && query[0] != '\0') {
    append(&command, &length, " --query=");
    append_quoted(&command, &length, query);
  }
  if (multi) {
    append(&command, &length, " --multi");
  }
  if (keep_order) {
    append(&command, &length, " --no-sort --tiebreak=index");
  }
  if (first_field) {
    append(&command, &length, " --delimiter='\t'");
  }
  if (preview != NULL) {
    append(&command, &length, " --preview-window=right,50%,border-left --preview=");
    append_quoted(&command, &length, preview);
  }
  if (command == NULL) {
    return NULL;
  }

  // fzf needs the terminal in its normal mode while it runs.
  lineedit_raw_off();
  fflush(stdout);
  FILE *picker = popen(command, "r");
  free(command);

  char *result = NULL;
  size_t result_length = 0;

  if (picker != NULL) {
    char *entry = NULL;
    size_t entry_size = 0;
    while (getline(&entry, &entry_size, picker) != -1) {
      entry[strcspn(entry, first_field ? "\t\n" : "\n")] = '\0';
      if (entry[0] == '\0') {
        continue;
      }
      if (result_length > 0) {
        append(&result, &result_length, " ");
      }
      // `~` must stay bare so it still expands to $HOME.
      if (strcmp(entry, "~") == 0) {
        append(&result, &result_length, "~");
      }
      else {
        append_quoted(&result, &result_length, entry);
      }
    }
    free(entry);
    pclose(picker);
  }

  lineedit_raw_on();
  return result;
}

static char *run_fzf(const char *source, const char *label, const char *query,
                     int multi, int preview, int keep_order) {
  return run_fzf_with(source, label, query, multi, preview ? FILE_PREVIEW : NULL, keep_order, 0);
}

// ---------------------------------------------------------------------------
// Package names for package managers: `yay -S fire<Tab>` lists packages,
// not files. Installing lists what's available, removing what's installed.
// ---------------------------------------------------------------------------

typedef struct {
  const char *source;   // prints "name<TAB>where" (or just "name") lines
  const char *preview;  // fzf preview for {1}
  const char *label;
}PackageList;

// "name<TAB>repo" from pacman's sync databases.
#define PACMAN_REPOS "pacman -Sl 2>/dev/null | awk '{print $2 \"\\t\" $1}'"
#define PACMAN_INSTALLED "pacman -Qq 2>/dev/null"

static const PackageList pkg_pacman_sync = {
  PACMAN_REPOS, "pacman -Si {1} 2>/dev/null", "pacman packages > " };
static const PackageList pkg_pacman_installed = {
  PACMAN_INSTALLED, "pacman -Qi {1} 2>/dev/null", "installed packages > " };
// yay keeps every repo + AUR name in a completion cache (-Pc).
static const PackageList pkg_yay_sync = {
  "{ yay -Pc 2>/dev/null || " PACMAN_REPOS "; }", "yay -Si {1} 2>/dev/null", "repo + AUR packages > " };
static const PackageList pkg_paru_sync = {
  "{ " PACMAN_REPOS "; paru -Slq --aur 2>/dev/null | awk '{print $1 \"\\tAUR\"}'; }",
  "paru -Si {1} 2>/dev/null", "repo + AUR packages > " };
static const PackageList pkg_dnf_available = {
  "dnf repoquery --available --queryformat '%{name}\\n' 2>/dev/null | sort -u",
  "dnf info --quiet {1} 2>/dev/null", "dnf packages > " };
static const PackageList pkg_rpm_installed = {
  "rpm -qa --queryformat '%{NAME}\\n' | sort -u", "rpm -qi {1} 2>/dev/null", "installed packages > " };
static const PackageList pkg_apt_available = {
  "apt-cache pkgnames 2>/dev/null | sort", "apt-cache show {1} 2>/dev/null", "apt packages > " };
static const PackageList pkg_dpkg_installed = {
  "dpkg-query -W -f='${binary:Package}\\n' 2>/dev/null", "dpkg -s {1} 2>/dev/null", "installed packages > " };
static const PackageList pkg_flatpak_remote = {
  "flatpak remote-ls --app --columns=application,name 2>/dev/null",
  "flatpak remote-info flathub {1} 2>/dev/null", "flatpak apps > " };
static const PackageList pkg_flatpak_installed = {
  "flatpak list --app --columns=application,name 2>/dev/null",
  "flatpak info {1} 2>/dev/null", "installed apps > " };
static const PackageList pkg_pip_installed = {
  "pip list --format=freeze 2>/dev/null | cut -d= -f1", "pip show {1} 2>/dev/null", "installed python packages > " };

// ---------------------------------------------------------------------------
// systemd units: `systemctl enable <Tab>` lists what can be enabled,
// `stop` what's running, and so on (--user for the user's own units).
// ---------------------------------------------------------------------------

#define UNIT_TYPES "--type=service,timer,socket,path,target --no-legend --plain --no-pager"
// "unit<TAB>description" for loaded units in `state`.
#define UNITS_IN(state) "systemctl %s list-units " UNIT_TYPES " --state=" state \
  " | awk '{d=\"\"; for (i = 5; i <= NF; i++) d = d \" \" $i; print $1 \"\\t\" d}'"
// "unit<TAB>state" for installed unit files in `state` (all when empty).
#define FILES_IN(state) "systemctl %s list-unit-files " UNIT_TYPES state \
  " | awk '{print $1 \"\\t\" $2}'"

typedef enum {
  UNITS_CAN_ENABLE, UNITS_ENABLED, UNITS_STOPPED, UNITS_RUNNING, UNITS_ALL,
  UNITS_UNMASKED, UNITS_MASKED, UNITS_FAILED
}UnitSet;

static const PackageList *unit_list(UnitSet set, int user) {
  static char source[1024], preview[160];
  static PackageList list;
  const char *scope = user ? "--user" : "";
  switch (set) {
    case UNITS_CAN_ENABLE:
      snprintf(source, sizeof(source), FILES_IN(" --state=disabled,indirect"), scope);
      list.label = "units to enable > ";
      break;
    case UNITS_ENABLED:
      snprintf(source, sizeof(source), FILES_IN(" --state=enabled,enabled-runtime,linked"), scope);
      list.label = "enabled units > ";
      break;
    case UNITS_STOPPED:
      // Every unit file that isn't masked, isn't a template and isn't running.
      snprintf(source, sizeof(source),
               "{ systemctl %s list-units " UNIT_TYPES " --state=active | awk '{print \"A \" $1}';"
               " systemctl %s list-unit-files " UNIT_TYPES " | awk '{print \"F \" $1 \" \" $2}'; }"
               " | awk '$1 == \"A\" {up[$2] = 1; next} $3 != \"masked\" && $2 !~ /@\\./ && !($2 in up)"
               " {print $2 \"\\t\" $3}'", scope, scope);
      list.label = "stopped units > ";
      break;
    case UNITS_RUNNING:
      snprintf(source, sizeof(source), UNITS_IN("active,reloading,activating"), scope);
      list.label = "running units > ";
      break;
    case UNITS_FAILED:
      snprintf(source, sizeof(source), UNITS_IN("failed"), scope);
      list.label = "failed units > ";
      break;
    case UNITS_UNMASKED:
      snprintf(source, sizeof(source),
               "systemctl %s list-unit-files " UNIT_TYPES " | awk '$2 != \"masked\" {print $1 \"\\t\" $2}'", scope);
      list.label = "units to mask > ";
      break;
    case UNITS_MASKED:
      snprintf(source, sizeof(source), FILES_IN(" --state=masked"), scope);
      list.label = "masked units > ";
      break;
    case UNITS_ALL:
    default:
      snprintf(source, sizeof(source), FILES_IN(""), scope);
      list.label = "units > ";
      break;
  }
  snprintf(preview, sizeof(preview), "SYSTEMD_COLORS=1 systemctl %s status --no-pager -n 20 {1} 2>&1", scope);
  list.source = source;
  list.preview = preview;
  return &list;
}

// Which units `systemctl <action>` wants, or -1 for actions without units.
static int unit_set_for(const char *action) {
  static const struct { const char *action; UnitSet set; } actions[] = {
    { "enable", UNITS_CAN_ENABLE }, { "reenable", UNITS_ENABLED }, { "disable", UNITS_ENABLED },
    { "start", UNITS_STOPPED },
    { "stop", UNITS_RUNNING }, { "restart", UNITS_ALL }, { "try-restart", UNITS_RUNNING },
    { "reload", UNITS_RUNNING }, { "reload-or-restart", UNITS_ALL }, { "kill", UNITS_RUNNING },
    { "freeze", UNITS_RUNNING }, { "thaw", UNITS_RUNNING },
    { "reset-failed", UNITS_FAILED },
    { "mask", UNITS_UNMASKED }, { "unmask", UNITS_MASKED },
    { "status", UNITS_ALL }, { "show", UNITS_ALL }, { "cat", UNITS_ALL }, { "edit", UNITS_ALL },
    { "is-active", UNITS_ALL }, { "is-enabled", UNITS_ALL }, { "is-failed", UNITS_ALL },
    { "list-dependencies", UNITS_ALL }, { "revert", UNITS_ALL }, { "preset", UNITS_ALL },
  };
  for (size_t i = 0;i < sizeof(actions) / sizeof(actions[0]);i++) {
    if (strcmp(actions[i].action, action) == 0) return actions[i].set;
  }
  return -1;
}

// The pacman-style operation in `word` (-S, -Syu, --sync...): 'S', 'R',
// 'Q', other capitals, or 0 when the word isn't one.
static char pacman_operation(const char *word) {
  if (strcmp(word, "--sync") == 0) return 'S';
  if (strcmp(word, "--remove") == 0) return 'R';
  if (strcmp(word, "--query") == 0) return 'Q';
  if (word[0] != '-' || word[1] == '-') return 0;
  for (const char *c = word + 1;*c != '\0';c++) {
    if (*c >= 'A' && *c <= 'Z') return *c;
  }
  return 0;
}

// Which package list Tab should offer, or NULL. `words` is the line up to
// (not including) the word being completed.
static const PackageList *package_list_for(ArgList *words) {
  int first = 0;
  // Look past sudo/doas and their options.
  while (first < words->count &&
         (strcmp(words->items[first], "sudo") == 0 || strcmp(words->items[first], "doas") == 0 ||
          strcmp(words->items[first], "run0") == 0 ||
          (first > 0 && words->items[first][0] == '-'))) {
    first++;
  }
  if (first >= words->count) return NULL;
  const char *command = words->items[first];
  const char *slash = strrchr(command, '/');
  if (slash != NULL) command = slash + 1;

  // The operation flag (pacman family) and the subcommand (everyone else).
  char operation = 0;
  const char *subcommand = NULL;
  for (int i = first + 1;i < words->count;i++) {
    char op = pacman_operation(words->items[i]);
    if (op && !operation) operation = op;
    if (words->items[i][0] != '-' && subcommand == NULL) subcommand = words->items[i];
  }
  const char *sub = subcommand ? subcommand : "";

  if (strcmp(command, "pacman") == 0) {
    if (operation == 'S') return &pkg_pacman_sync;
    if (operation == 'R' || operation == 'Q') return &pkg_pacman_installed;
    return NULL;
  }
  if (strcmp(command, "yay") == 0 || strcmp(command, "paru") == 0) {
    // With no operation, `yay firefox` searches and installs.
    if (operation == 'S' || operation == 0) {
      return command[0] == 'y' ? &pkg_yay_sync : &pkg_paru_sync;
    }
    if (operation == 'R' || operation == 'Q') return &pkg_pacman_installed;
    return NULL;
  }
  if (strcmp(command, "dnf") == 0 || strcmp(command, "dnf5") == 0 || strcmp(command, "yum") == 0) {
    if (!strcmp(sub, "install") || !strcmp(sub, "in")) return &pkg_dnf_available;
    if (!strcmp(sub, "remove") || !strcmp(sub, "rm") || !strcmp(sub, "erase") ||
        !strcmp(sub, "reinstall") || !strcmp(sub, "upgrade") || !strcmp(sub, "update")) {
      return &pkg_rpm_installed;
    }
    if (!strcmp(sub, "info")) return &pkg_dnf_available;
    return NULL;
  }
  if (strcmp(command, "apt") == 0 || strcmp(command, "apt-get") == 0) {
    if (!strcmp(sub, "install") || !strcmp(sub, "show")) return &pkg_apt_available;
    if (!strcmp(sub, "remove") || !strcmp(sub, "purge") || !strcmp(sub, "reinstall")) {
      return &pkg_dpkg_installed;
    }
    return NULL;
  }
  if (strcmp(command, "flatpak") == 0) {
    if (!strcmp(sub, "install")) return &pkg_flatpak_remote;
    if (!strcmp(sub, "uninstall") || !strcmp(sub, "run") || !strcmp(sub, "info") ||
        !strcmp(sub, "update")) {
      return &pkg_flatpak_installed;
    }
    return NULL;
  }
  if (strcmp(command, "systemctl") == 0) {
    int user = 0;
    for (int i = first + 1;i < words->count;i++) {
      if (strcmp(words->items[i], "--user") == 0) user = 1;
    }
    if (subcommand == NULL) {
      // Still typing the action itself: offer the actions.
      static const PackageList actions = {
        "printf '%s\\t%s\\n'"
        " status 'show a unit and its latest log lines'"
        " start 'start a unit now' stop 'stop a running unit'"
        " restart 'stop and start a unit' reload 'reread the configuration of a unit'"
        " enable 'start a unit at boot (--now: also now)' disable 'stop starting a unit at boot'"
        " mask 'stop a unit from ever starting' unmask 'undo mask'"
        " is-active 'is the unit running?' is-enabled 'does the unit start at boot?'"
        " list-units 'units that are loaded' list-unit-files 'every installed unit'"
        " list-timers 'scheduled timers' --failed 'units that failed'"
        " reset-failed 'clear a failed state' cat 'show the files of a unit' edit 'override a unit'"
        " daemon-reload 'reread unit files after editing them' reboot 'restart the computer'"
        " poweroff 'shut down' suspend 'sleep'",
        NULL, "systemctl > " };
      return &actions;
    }
    int set = unit_set_for(sub);
    return set < 0 ? NULL : unit_list((UnitSet)set, user);
  }
  if (strcmp(command, "journalctl") == 0) {
    // journalctl -u <unit>: the word before the one being typed.
    const char *previous = words->items[words->count - 1];
    int user = 0;
    for (int i = first + 1;i < words->count;i++) {
      if (strcmp(words->items[i], "--user") == 0 || strcmp(words->items[i], "--user-unit") == 0) user = 1;
    }
    if (!strcmp(previous, "-u") || !strcmp(previous, "--unit") || !strcmp(previous, "--user-unit")) {
      return unit_list(UNITS_ALL, user);
    }
    return NULL;
  }
  if ((strcmp(command, "pip") == 0 || strcmp(command, "pip3") == 0) && !strcmp(sub, "uninstall")) {
    return &pkg_pip_installed;
  }
  return NULL;
}

// The shell command printing "name<TAB>details" lines for the list Tab
// should offer after `words` (the line before the word being typed), or
// NULL when the command has no such list.
const char *fzf_list_source(ArgList *words) {
  const PackageList *list = package_list_for(words);
  return list ? list->source : NULL;
}

static int is_option(const char *word) {
  return word[0] == '-' && word[1] != '\0';
}

int fzf_on_space(EditBuffer *line) {
  if (!pick_on_space || line->length == 0 || line->data[line->length - 1] == ' ') {
    return 0;
  }

  ArgList words;
  arglist_init(&words);
  if (parser_split_words(line->data, &words) <= 0) {
    // Still inside a quote, or nothing typed yet.
    arglist_free(&words);
    return 0;
  }

  // `sudo nvim ` should behave like `nvim `.
  int command_index = 0;
  if (strcmp(words.items[0], "sudo") == 0 && words.count > 1) {
    command_index = 1;
  }

  const PickerSpec *spec = spec_for(words.items[command_index]);
  int picked_args = 0;
  for (int i = command_index + 1;i < words.count;i++) {
    if (!is_option(words.items[i])) {
      picked_args++;
    }
  }
  char label[COMMAND_NAME_MAX + 4];
  snprintf(label, sizeof(label), "%s > ", words.items[command_index]);
  arglist_free(&words);

  if (spec == NULL || picked_args >= spec->max_args) {
    return 0;
  }
  if (!fzf_enabled()) {
    show_missing_hint();
    return 0;
  }

  // The space the user typed.
  editbuf_insert(line, " ");

  // cp/mv chain: pick the source, then straight on to the destination.
  while (picked_args < spec->max_args) {
    PickKind kind = (picked_args == 0) ? spec->first : spec->rest;
    int multi = spec->multi && picked_args == 0;
    char *choice = run_fzf(source_for(kind), label, NULL, multi, 1, kind == PICK_DIRS);
    if (choice == NULL) {
      break;
    }
    editbuf_insert(line, choice);
    free(choice);
    picked_args++;
    if (picked_args < spec->max_args) {
      editbuf_insert(line, " ");
    }
  }
  return 1;
}

// Writes every command name (builtins + $PATH) to `file`, one per line.
static void write_command_names(FILE *file) {
  builtin_write_names(file);

  const char *path = getenv("PATH");
  if (path == NULL) {
    return;
  }
  char *copy = strdup(path);
  if (copy == NULL) {
    return;
  }

  for (char *dir = strtok(copy, ":");dir != NULL;dir = strtok(NULL, ":")) {
    DIR *listing = opendir(dir);
    if (listing == NULL) {
      continue;
    }
    struct dirent *entry;
    while ((entry = readdir(listing)) != NULL) {
      if (entry->d_name[0] == '.') {
        continue;
      }
      char full[PATH_MAX];
      snprintf(full, sizeof(full), "%s/%s", dir, entry->d_name);
      if (access(full, X_OK) == 0) {
        fprintf(file, "%s\n", entry->d_name);
      }
    }
    closedir(listing);
  }
  free(copy);
}

// Creates a temp file for picker input; returns its path (malloc'd).
static char *temp_list(FILE **file_out) {
  const char *tmp = getenv("TMPDIR");
  if (tmp == NULL || tmp[0] == '\0') {
    tmp = "/tmp";
  }
  size_t size = strlen(tmp) + 32;
  char *path = malloc(size);
  if (path == NULL) {
    return NULL;
  }
  snprintf(path, size, "%s/tarsh-list-XXXXXX", tmp);
  int fd = mkstemp(path);
  if (fd < 0) {
    free(path);
    return NULL;
  }
  *file_out = fdopen(fd, "w");
  if (*file_out == NULL) {
    close(fd);
    unlink(path);
    free(path);
    return NULL;
  }
  return path;
}

int fzf_on_tab(EditBuffer *line) {
  if (!fzf_enabled()) {
    return 0;
  }

  // The word being completed runs from the last space to the cursor.
  size_t word_start = line->cursor;
  while (word_start > 0 && line->data[word_start - 1] != ' ') {
    word_start--;
  }
  size_t word_length = line->cursor - word_start;

  char query[PATH_MAX];
  snprintf(query, sizeof(query), "%.*s", (int)word_length, line->data + word_start);

  int is_command_word = 1;
  for (size_t i = 0;i < word_start;i++) {
    if (line->data[i] != ' ') {
      is_command_word = 0;
      break;
    }
  }

  char *choice = NULL;
  if (is_command_word) {
    FILE *list = NULL;
    char *list_path = temp_list(&list);
    if (list_path == NULL) {
      return 0;
    }
    write_command_names(list);
    fclose(list);

    char *quoted_path = shell_quote(list_path);
    char source[PATH_MAX + 32];
    snprintf(source, sizeof(source), "sort -u %s", quoted_path ? quoted_path : list_path);
    free(quoted_path);

    choice = run_fzf(source, "command > ", query, 0, 0, 0);
    unlink(list_path);
    free(list_path);
  }
  else if (query[0] == '-') {
    // Options with what they do, fish-style.
    ArgList words;
    arglist_init(&words);
    ArgList *names = NULL, *descriptions = NULL;
    int found = parser_split_words(line->data, &words) > 0 &&
                complete_options(words.items[0], &names, &descriptions) > 0;
    char label[96];
    snprintf(label, sizeof(label), "%.80s options > ", found ? words.items[0] : "");
    arglist_free(&words);
    if (!found) {
      return 0;
    }
    FILE *list = NULL;
    char *list_path = temp_list(&list);
    if (list_path == NULL) {
      return 0;
    }
    for (int i = 0;i < names->count;i++) {
      fprintf(list, "%-26s %s\n", names->items[i], descriptions->items[i]);
    }
    fclose(list);
    char *quoted_path = shell_quote(list_path);
    char source[PATH_MAX + 32];
    snprintf(source, sizeof(source), "cat %s", quoted_path ? quoted_path : list_path);
    free(quoted_path);
    char *picked = run_fzf(source, label, query, 0, 0, 1);
    unlink(list_path);
    free(list_path);
    if (picked != NULL) {
      // The picked line is "option  description" (quoted): keep the option.
      const char *start = picked[0] == '\'' ? picked + 1 : picked;
      size_t length = strcspn(start, " '");
      choice = strndup(start, length);
      free(picked);
    }
  }
  else {
    // Use the command's own picker kind when it has one.
    ArgList words;
    arglist_init(&words);
    PickKind kind = PICK_ANY;
    const PackageList *packages = NULL;
    // Which list fits depends on what comes before the word being typed.
    char *before = strndup(line->data, word_start);
    ArgList before_words;
    arglist_init(&before_words);
    if (before != NULL && parser_split_words(before, &before_words) > 0) {
      packages = package_list_for(&before_words);
    }
    arglist_free(&before_words);
    free(before);
    if (parser_split_words(line->data, &words) > 0) {
      const PickerSpec *spec = spec_for(words.items[0]);
      if (spec != NULL) {
        kind = spec->first;
      }
    }
    arglist_free(&words);
    if (packages != NULL) {
      choice = run_fzf_with(packages->source, packages->label, query, 1,
                            packages->preview, 0, 1);
    }
    else {
      choice = run_fzf(source_for(kind), "path > ", query, 1, 1, kind == PICK_DIRS);
    }
  }

  if (choice == NULL) {
    return 1;
  }

  // Replace the partial word with the pick.
  editbuf_delete_before(line, word_length);
  editbuf_insert(line, choice);
  free(choice);
  return 1;
}

int fzf_on_history(EditBuffer *line) {
  if (!fzf_enabled()) {
    show_missing_hint();
    return 0;
  }

  FILE *list = NULL;
  char *list_path = temp_list(&list);
  if (list_path == NULL) {
    return 0;
  }
  // Newest first, each command once.
  int total = lineedit_history_count();
  for (int i = total - 1;i >= 0;i--) {
    const char *entry = lineedit_history_get(i);
    int seen = 0;
    for (int j = total - 1;j > i;j--) {
      if (strcmp(lineedit_history_get(j), entry) == 0) {
        seen = 1;
        break;
      }
    }
    if (!seen) {
      fprintf(list, "%s\n", entry);
    }
  }
  fclose(list);

  char *quoted_path = shell_quote(list_path);
  char source[PATH_MAX + 32];
  snprintf(source, sizeof(source), "cat %s", quoted_path ? quoted_path : list_path);
  free(quoted_path);

  // Read the raw line back ourselves: history entries must not be quoted.
  char *command = NULL;
  size_t length = 0;
  append(&command, &length, source);
  append(&command, &length,
         " | fzf --height=40% --reverse --border=rounded --no-sort --tiebreak=index"
         " --prompt='history > ' --header='Enter: use this command   Esc: cancel'");
  if (line->length > 0) {
    append(&command, &length, " --query=");
    append_quoted(&command, &length, line->data);
  }

  lineedit_raw_off();
  fflush(stdout);
  FILE *picker = command ? popen(command, "r") : NULL;
  free(command);

  char *entry = NULL;
  size_t entry_size = 0;
  if (picker != NULL) {
    if (getline(&entry, &entry_size, picker) != -1) {
      entry[strcspn(entry, "\n")] = '\0';
      line->length = 0;
      line->cursor = 0;
      line->data[0] = '\0';
      editbuf_insert(line, entry);
    }
    pclose(picker);
  }
  free(entry);
  lineedit_raw_on();

  unlink(list_path);
  free(list_path);
  return 1;
}
