#ifndef COMPLETE_H
#define COMPLETE_H

#include "lineedit.h"

#include "parser.h"

// Tab completion candidates for the word before the cursor: commands (first
// word), options with their descriptions (a word starting with -), or paths
// (folders only after cd). `items` gets the full, unescaped replacement
// words, `notes` a description for each ("" when there's none), and
// *word_start where the word begins. Returns how many.
int complete_collect(const EditBuffer *line, ArgList *items, ArgList *notes, size_t *word_start);

// Backslash-escapes a completion for the command line (spaces, quotes...).
// Returns a malloc'd string.
char *complete_escape(const char *word);

// The options `command` takes, with a description each (from its man
// page, or --help for system programs). Cached. Returns how many.
int complete_options(const char *command, ArgList **names, ArgList **descriptions);

#endif
