/* Log: shown by the platform (terminal, or the 3DS bottom screen) and written to a file. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "platform.h"

int g_log_level = LOG_INFO;
static FILE *log_file;

static const char *level_names[] = {"ERREUR", "attention", "info", "debug", "trace"};

void log_open(const char *path) {
    log_file = fopen(path, "w");
    if (!log_file) platform_log(LOG_WARN, "journal", "impossible d'ouvrir le fichier du journal");
    const char *base = strrchr(path, '/');
    session_track(log_file, base ? base + 1 : path, 0);   /* (journal.log on the console: its live copy) */
}

static void vlog(int level, const char *cat, const char *fmt, va_list ap) {
    char msg[1024];
    vsnprintf(msg, sizeof msg, fmt, ap);
    if (level <= g_log_level) platform_log(level, cat, msg);
    if (log_file) {
        char line[1200];
        int n = snprintf(line, sizeof line, "[%6llu] %-9s %-8s %s\n", (unsigned long long)g_frame, level_names[level],
                         cat, msg);
        if (n >= (int)sizeof line) n = (int)sizeof line - 1;
        if (n > 0) {
            session_write(log_file, line, (size_t)n);         /* (3DS: written by diag.c's thread) */
            live_append("journal.log", line, (size_t)n);   /* the live copy on the PC (3DS) */
        }
        if (level <= LOG_WARN) session_flush(log_file);
    }
}

const char *log_level_name(int level) { return level_names[level]; }

/* Every second (boot.c): on the console, written by diag.c's thread, the game does not wait. */
void log_flush_soon(void) { session_flush(log_file); }

void log_flush(void) {
    session_sync();
    if (log_file) fflush(log_file);
}

void log_msg(int level, const char *cat, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vlog(level, cat, fmt, ap);
    va_end(ap);
}

void fatal(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char msg[1024];
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    log_msg(LOG_ERROR, "fatal", "%s", msg);
    char why[1100];
    snprintf(why, sizeof why, "arrêt sur erreur : %s", msg);
    diag_close(why);
    if (log_file) {
        session_forget(log_file);
        fclose(log_file);
        log_file = NULL;
    }
    platform_exit(1);
}
