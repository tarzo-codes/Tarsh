#ifndef COMPLETE_H
#define COMPLETE_H

#include "lineedit.h"
#include "parser.h"

// One thing Tab can put in place of the word being typed.
typedef struct {
  char *text;          // the whole replacement word, unescaped ("src/main.c")
  char *description;   // what it is ("" when nothing is known)
  int is_dir;          // a folder: completes with "/" and keeps going
  int rank;            // 0 starts with the word, 1 same ignoring case,
                       // 2 contains it, 3 has its letters in order
}Completion;

typedef struct {
  Completion *items;
  int count;
  int capacity;
  size_t word_start;   // where the word being completed starts in the line
  char *word;          // that word as typed (unescaped)
}CompletionSet;

// Everything that fits the word before the cursor, best matches first:
//   - command names in command position (after |, ;, && too)
//   - package and service lists for pacman, yay, paru, dnf, apt, systemctl...
//   - whatever the command's bash completion offers (subcommands like
//     `btrfs subvolume create`, options, branches, hosts...)
//   - the command's options with descriptions (man page or --help)
//   - files in the folder being typed
// When nothing starts with the word, the closest matches are returned.
// `quick` skips the slow sources (big package lists): used for the grey
// suggestion while typing. Returns the count.
int complete_collect(const EditBuffer *line, CompletionSet *set, int quick);
void complete_free(CompletionSet *set);

// The word as it should be typed on the line (spaces etc. escaped).
// malloc'd.
char *complete_escape(const char *word);

// The options `command` takes, with a description each (from its man
// page, or --help for system programs). Cached. Returns how many.
int complete_options(const char *command, ArgList **names, ArgList **descriptions);

#endif
