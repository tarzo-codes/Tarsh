# Customizing tarsh

Everything personal lives in `~/.config/tarsh/`:

| file | what's in it | edit with |
| --- | --- | --- |
| `tarshrc` | commands run at startup: aliases, abbreviations, variables | `config` |
| `config.t` | settings (below) | `config settings` |
| `theme.t` | your prompt theme | `theme edit` (browser) or `config theme` |
| `universal` | universal variables (`set -U`) | `set -U NAME value` |
| `functions/` | saved functions | `funcsave NAME`, `funced NAME` |
| `history` | your command history | `history clear`, `history delete TEXT` |

## tarshrc: your startup file

tarsh doesn't read `~/.bashrc`. Your startup file is `~/.config/tarsh/tarshrc`, written in tarsh's own syntax (commands and tarsh script). The first run creates it with a few useful aliases. A typical one:

```sh
alias ll='ls -lh'
alias ..='cd ..'
abbr gco git checkout
export EDITOR=nvim
set -x PATH "$HOME/.local/bin" $PATH
lang fish
```

`import-rc` copies the `alias` and `export` lines from `~/.bashrc`, `~/.bash_aliases`, `~/.zshrc` and `~/.profile`. Login shells also run `/etc/profile` and `~/.profile` through `sh` first, so system settings keep working.

## config.t: settings

```ini
FORMAT=[%u@%h] %w (%l) %s
DEPTH=1
SHOW_TIME=1
SYMBOL=$
RIGHT_FORMAT=
STARSHIP=auto
FZF=1
FZF_COMMANDS=cd,cp,mv,rm,nvim,vim,nano,cat,less,code,source
SHELL_LANG=bash
EXPLAIN=1
HIGHLIGHT=1
AUTOSUGGEST=1
GREETING=
HINTS=1
LIVE=1
LIVE_COMMANDS=grep,egrep,fgrep,rg,awk,sed,cut,sort,uniq,head,tail,wc,tr,jq,column,nl,rev,tac,cat,echo,printf,ls,seq,find,fold,paste
LIVE_LINES=6
LIVE_DELAY=300
```

| key | meaning |
| --- | --- |
| `FORMAT` | the classic prompt (used when no theme is on): `%u` user, `%h` host, `%w` folder, `%l` shell language, `%s` symbol, `%t` last duration, `%?` last exit status, `%%` a percent sign |
| `DEPTH` | how many folders `%w` shows (`0` = the whole path) |
| `SHOW_TIME`, `SYMBOL` | whether `%t` shows; what `%s` shows |
| `RIGHT_FORMAT` | a prompt at the right edge of the line, with the same `%` codes as `FORMAT` (e.g. `%t %?`). It steps aside when what you type gets long |
| `STARSHIP` | use the [starship](https://starship.rs) prompt: `auto` (when it's installed and `~/.config/starship.toml` exists, unless a tarsh theme is on), `on` or `off`. See [Starship](#starship) |
| `FZF`, `PICK_ON_SPACE`, `FZF_COMMANDS` | turn the fzf pickers off (Ctrl+T, Ctrl+R); `PICK_ON_SPACE=1` also opens one on space after the commands in `FZF_COMMANDS` (also supported: `vi`, `micro`, `hx`, `emacs`, `bat`, `ls`, `ln`, `rmdir`, `pushd`, `chmod`) |
| `SHELL_LANG` | `bash`, `zsh`, `fish` or `sh`: the shell used when tarsh can't tell which one a line was written for (`lang NAME` changes it for the session) |
| `EXPLAIN` | `0` hides the one-line notes after bash/zsh/fish commands (`explain off` for the session) |
| `HIGHLIGHT`, `AUTOSUGGEST` | syntax highlighting and grey suggestions while typing (from history and completions; Shift+Tab or → accepts) |
| `GREETING` | a line of text to show at startup |
| `HINTS` | explain `|` / `>` / `>>` / `<<` chains under the prompt as you type |
| `LIVE` | run the line in a sandbox and show its output as you type |
| `LIVE_COMMANDS` | which commands may be previewed (every command in the line must be listed). The sandbox can't write, delete or rename files, use the network or signal other programs, so even a risky entry can't do harm |
| `LIVE_LINES`, `LIVE_DELAY` | how many output lines to show (1 to 30); how long to wait after you stop typing (milliseconds) |

## Prompt themes

the prompt is built from **segments** you arrange and color yourself:

| segment | shows |
| --- | --- |
| `cwd` | the folder you're in (`~` for home, last *n* folders) |
| `git` | branch, a ● when there are changes or `+staged ~modified ?untracked` counts, `⇡ahead ⇣behind` |
| `langs` | languages found in the folder (python, node, rust, go, java, kotlin, c, c++, ruby, php, lua, elixir, haskell, dart, zig, swift, .NET, deno, docker), optionally with versions, in each language's own color |
| `venv` | the active Python virtualenv / conda env |
| `status`, `duration`, `jobs` | exit code after a failure, how long a slow command took, how many jobs are running |
| `user`, `host`, `userhost`, `os`, `shell`, `time` | who, where, your distro's logo, bash/zsh/fish, the clock |
| `symbol` | the `❯` you type after; can turn red when the last command failed |
| `text`, `newline` | anything you like; a second line |

each segment has its own text and background color (terminal colors, 256-color numbers or any `#hex`), bold/italic, an icon, text before/after it, and colors for "after an error". segments join with **powerline** arrows, **round** pills, **slant** edges, plain blocks, or as plain text. glyphs come in three sets: **nerd** (needs a [Nerd Font](https://www.nerdfonts.com) in your terminal), **unicode**, or **ascii** for any terminal. hex colors are converted automatically for terminals with 256 or 16 colors.

### The theme editor

```
theme edit
```

opens the theme editor in your browser:

- **live preview** drawn by tarsh's own engine with the real git branch and languages of the folder you're in, both normally and after a failed command
- **segments list**: add, drag to reorder, duplicate, remove
- **colors**: terminal colors, ready-made Nord / Catppuccin / Gruvbox / Tokyo Night palettes, or any color
- **glyph picker**: searchable Nerd Font icons for git, folders, languages, operating systems and more, or paste your own
- **presets** to start from, and a `theme.t` tab to edit the file directly with warnings for mistakes
- **Save** applies it to your shell straight away; **Done** (or Enter in the terminal) closes the editor

the editor only listens on `127.0.0.1`, uses a secret link, and runs only while it's open. on a machine without a browser (e.g. over ssh), `theme edit --no-open` prints the link and the `ssh -L` command to reach it from your computer.

### Theme commands

| command | does |
| --- | --- |
| `theme list` / `theme use NAME` | built-in themes: `powerline`, `rounded`, `minimal`, `boxed`, `classic` |
| `theme off` / `theme on` | switch between your theme and the classic `FORMAT` prompt |
| `theme reload`, `config theme` | re-read `theme.t` / edit it in your text editor |
| `theme starship` / `theme starship off` | use the starship prompt instead, or go back (this session) |

themes live in `~/.config/tarsh/theme.t`, a plain text file:

```ini
[theme]
name=mine
separator=powerline
glyphs=nerd

[segment]
type=cwd
fg=#ffffff
bg=#5e81ac
depth=2

[segment]
type=git
fg=black
bg=yellow
counts=1

[segment]
type=symbol
fg=green
error_fg=red
```

## Starship

Already using [starship](https://starship.rs) in bash or zsh? tarsh can show the same prompt, styled by the same `~/.config/starship.toml`.

1. Install starship if you haven't: `curl -sS https://starship.rs/install.sh | sh` (or your package manager).
2. That's usually it. With the default `STARSHIP=auto`, tarsh uses starship whenever it's installed and you have a `starship.toml`. To use it without a config file, or over a tarsh theme, set `STARSHIP=on` in `config settings`. Try it first with `theme starship`.

Don't add `eval "$(starship init ...)"` to tarshrc: the `STARSHIP` setting replaces it. `import-rc` notices that line in your `.bashrc` or `.zshrc` and turns starship on for you.

tarsh passes starship the last exit status, how long the command took, the number of background jobs and the terminal width, so the `character` (✗ after a failure), `status`, `cmd_duration` and `jobs` modules work as they do elsewhere. Multi-line prompts (`add_newline`, `$line_break`), emoji and wide characters (CJK) work too: the cursor lands where it should.

If starship fails or takes more than 2 seconds, tarsh says so, uses its own prompt for the rest of the session, and lets you try again with `theme starship`. Starship's `right_format` (a right-hand prompt) works too: it sits at the right edge of the line you're typing on and steps aside when the line gets long.

## Key bindings

Every key in the line editor can be changed with `bind`. Put the lines in `~/.config/tarsh/tarshrc` to keep them:

```sh
bind ctrl-f accept-suggestion     # Ctrl+F takes the grey suggestion
bind tab fzf-complete             # back to an fzf picker on Tab
bind ctrl-space complete          # the Tab menu on Ctrl+Space
bind ctrl-t none                  # unbind
```

`bind` alone shows what each key does, `bind KEY` one key, `bind -l` the actions, `bind --reset` the defaults.

| default | action |
| --- | --- |
| Tab | `complete`: the menu; again moves to the next choice |
| Shift+Tab | `accept-suggestion`: the grey suggestion, or the best completion |
| Enter | `accept-line` (in the menu: take the choice) |
| Escape | `cancel`: close the menu, putting back what was typed |
| Ctrl+T | `fzf-complete` |
| Ctrl+R | `history-search` |
| ↑ / Ctrl+P, ↓ / Ctrl+N | `history-previous`, `history-next` (in the menu: move a row) |
| ← / Ctrl+B, → / Ctrl+F | `backward-char`, `forward-char` (→ at the end takes the suggestion) |
| Home / Ctrl+A, End / Ctrl+E | `beginning-of-line`, `end-of-line` |
| Ctrl+← / Alt+B, Ctrl+→ | `backward-word`, `forward-word` |
| Alt+F | `accept-suggestion-word` |
| Alt+← / Alt+→ | `prevd-or-backward-word`, `nextd-or-forward-word` |
| Backspace, Delete, Ctrl+D | `backward-delete-char`, `delete-char`, `delete-char-or-exit` |
| Ctrl+K, Ctrl+U, Ctrl+W, Alt+D | `kill-line`, `backward-kill-line`, `backward-kill-word`, `kill-word` |
| Ctrl+L, Ctrl+C, Alt+. | `clear-screen`, `cancel-line`, `insert-last-argument` |

Keys are written `tab`, `shift-tab`, `enter`, `escape`, `space`, `backspace`, `delete`, `up`, `down`, `left`, `right`, `home`, `end`, `pageup`, `pagedown`, `f1`..`f12`, `ctrl-x`, `alt-x`, and `ctrl-`/`alt-`/`shift-` with the arrows.
