#ifndef I76_IMPORTER_H
#define I76_IMPORTER_H

#include <stddef.h>

/* Config/data root for the current user, e.g. ~/.config/i76-recomp on Linux
 * or %APPDATA%/i76-recomp on Windows. */
int i76_config_root(char *out, size_t n);

/* 1 when the game data needed to start the game is present in dir. */
int i76_game_data_ok(const char *dir);

/* Import game data into game_dir from the three CD images or the two GOG
 * installers (auto-detected in source_dir and common locations).  When
 * interactive is non-zero and needed files are missing, ask for a folder or
 * file path on stdin.  Returns 0 on success. */
int i76_import_game_data(const char *game_dir, const char *source_dir, int interactive);

#endif
