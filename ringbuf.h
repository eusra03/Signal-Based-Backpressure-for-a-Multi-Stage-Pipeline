#ifndef RINGBUF_H
#define RINGBUF_H
#include <pthread.h>
#include <stddef.h>

typedef struct {
    int id;                  // which item this is
    long long t_created_ns;  // when it was created (for latency later)
} item_t;

typedef struct {
    item_t *data;
    size_t capacity, head, tail, count;
    pthread_mutex_t lock;
    pthread_cond_t not_full, not_empty;
} ringbuf_t;

int    rb_init(ringbuf_t *rb, size_t capacity);
void   rb_destroy(ringbuf_t *rb);
void   rb_push(ringbuf_t *rb, item_t it);  // blocks if full
item_t rb_pop(ringbuf_t *rb);              // blocks if empty
int    rb_try_pop(ringbuf_t *rb, item_t *out);   // returns 0 immediately if empty
size_t rb_count(ringbuf_t *rb);
#endif
