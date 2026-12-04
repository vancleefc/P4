#define _POSIX_C_SOURCE 200809L
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include "filetable.h"
 
typedef struct entry {
    char *name;
    int readers;          /* number of clients reading */
    int writer;           /* 1 if some client is writing */
    struct entry *next;
} entry;
 
static entry *table = NULL;
static pthread_mutex_t ft_lock = PTHREAD_MUTEX_INITIALIZER;
 
/* caller must hold ft_lock */
static entry *find(const char *name)
{
    for (entry *e = table; e; e = e->next)
        if (strcmp(e->name, name) == 0) return e;
    return NULL;
}
 
/* caller must hold ft_lock; drops entries nobody is using */
static void prune(entry *target)
{
    if (target->readers || target->writer) return;
    entry **pp = &table;
    while (*pp && *pp != target) pp = &(*pp)->next;
    if (*pp) {
        *pp = target->next;
        free(target->name);
        free(target);
    }
}
 
int ft_acquire(const char *name, char mode)
{
    int rc = 0;
    pthread_mutex_lock(&ft_lock);
 
    entry *e = find(name);
    if (!e) {
        e = calloc(1, sizeof *e);
        e->name = strdup(name);
        e->next = table;
        table = e;
    }
 
    if (e->writer) {
        rc = 14;
    } else if (mode == 'W' && e->readers > 0) {
        rc = 13;
    } else if (mode == 'W') {
        e->writer = 1;
    } else {
        e->readers++;
    }
 
    if (rc) prune(e);
    pthread_mutex_unlock(&ft_lock);
    return rc;
}
 
void ft_release(const char *name, char mode)
{
    pthread_mutex_lock(&ft_lock);
    entry *e = find(name);
    if (e) {
        if (mode == 'W') e->writer = 0;
        else if (e->readers > 0) e->readers--;
        prune(e);
    }
    pthread_mutex_unlock(&ft_lock);
}
 
char ft_status(const char *name)
{
    char s = '-';
    pthread_mutex_lock(&ft_lock);
    entry *e = find(name);
    if (e) {
        if (e->writer) s = 'w';
        else if (e->readers) s = 'r';
    }
    pthread_mutex_unlock(&ft_lock);
    return s;
}