/*
 * port_dir.c - the files in a folder (port addition: the CUSTOM LEVEL list).
 * Kept apart so <windows.h> stays out of the rest of the game.
 */
#include <stdio.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <dirent.h>
#include <strings.h>
#include <sys/stat.h>
#endif

#ifndef _WIN32
/* Preserve exact spellings when present. Otherwise choose a stable match if
 * the directory contains names that differ only by case. */
static int case_entry(const char *dir, const char *wanted, char *out, size_t capacity, int directory)
{
    DIR *d = opendir(dir);
    struct dirent *entry;
    char best[256] = "";
    int len;
    if (!d) return 0;
    while ((entry = readdir(d))) {
        const char *name = entry->d_name;
        struct stat st;
        if (strcasecmp(name, wanted) || strlen(name) >= sizeof best) continue;
        len = snprintf(out, capacity, "%s/%s", dir, name);
        if (len < 0 || (size_t)len >= capacity || stat(out, &st) != 0) continue;
        if (directory ? !S_ISDIR(st.st_mode) : !S_ISREG(st.st_mode)) continue;
        if (!strcmp(name, wanted)) { strcpy(best, name); break; }
        if (!best[0] || strcmp(name, best) < 0) strcpy(best, name);
    }
    closedir(d);
    if (!best[0]) return 0;
    len = snprintf(out, capacity, "%s/%s", dir, best);
    return len >= 0 && (size_t)len < capacity;
}

int port_case_file(char *out, size_t capacity, const char *dir, const char *folder, const char *name)
{
    char resolved[1024];
    return case_entry(dir, folder, resolved, sizeof resolved, 1) &&
           case_entry(resolved, name, out, capacity, 0);
}
#endif

/* Publish a completed save from a temporary file in the same directory. */
int port_replace_file(const char *tmp, const char *destination)
{
#ifdef _WIN32
    return MoveFileExA(tmp, destination, MOVEFILE_REPLACE_EXISTING) != 0;
#else
    return rename(tmp, destination) == 0;
#endif
}

/* up to max file names (not folders) in dir; the number found */
int port_list_files(const char *dir, char (*names)[128], int max)
{
    int n = 0;
#ifdef _WIN32
    char pat[1100];
    WIN32_FIND_DATAA fd;
    HANDLE h;
    snprintf(pat, sizeof pat, "%s\\*", dir);
    h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        if (strlen(fd.cFileName) >= 128) continue;
        strcpy(names[n++], fd.cFileName);
    } while (n < max && FindNextFileA(h, &fd));
    FindClose(h);
#else
    DIR *d = opendir(dir);
    struct dirent *e;
    if (!d) return 0;
    while (n < max && (e = readdir(d)) != NULL) {
        char full[1400];
        struct stat st;
        if (e->d_name[0] == '.' || strlen(e->d_name) >= 128) continue;
        snprintf(full, sizeof full, "%s/%s", dir, e->d_name);
        if (stat(full, &st) != 0 || S_ISDIR(st.st_mode)) continue;
        strcpy(names[n++], e->d_name);
    }
    closedir(d);
#endif
    return n;
}
