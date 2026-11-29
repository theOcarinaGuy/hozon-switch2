#pragma once
#include <stdint.h>

#define HOZON_VERSION "1.0.0"
#define MAX_FOLDERS 16

typedef struct {
    char name[64];       /* label + state key */
    char local[512];     /* e.g. sdmc:/retroarch/saves */
    char remote[64];     /* server root, e.g. retroarch-saves */
} FolderMap;

typedef struct {
    char server[256];
    char token[128];
    int native_enabled;
    char native_remote[64]; /* server root for console saves, e.g. eden */
    FolderMap folders[MAX_FOLDERS];
    int nfolders;
    int dry_run;
} Config;

typedef struct {
    int in_sync, pushed, pulled, conflicts_skipped, errors, warnings;
} Stats;

/* Parse <data_dir>/hozon.ini. Returns 0, or -1 with a message logged. */
int hozon_load_config(Config *cfg);
/* One full pass over every mapping. */
int hozon_sync(Config *cfg, Stats *st);
