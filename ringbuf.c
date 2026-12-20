#include "ringbuf.h"
#include <stdlib.h>

int rb_init(ringbuf_t *rb, size_t capacity) {
    rb->data = malloc(capacity * sizeof(item_t));
    if (!rb->data) return -1;
    rb->capacity = capacity;
    rb->head = rb->tail = rb->count = 0;
    pthread_mutex_init(&rb->lock, NULL);
    pthread_cond_init(&rb->not_full, NULL);
    pthread_cond_init(&rb->not_empty, NULL);
    return 0;
}

void rb_destroy(ringbuf_t *rb) {
    free(rb->data);
    pthread_mutex_destroy(&rb->lock);
    pthread_cond_destroy(&rb->not_full);
    pthread_cond_destroy(&rb->not_empty);
}

void rb_push(ringbuf_t *rb, item_t it) {
    pthread_mutex_lock(&rb->lock);
    while (rb->count == rb->capacity)            // full: sleep
        pthread_cond_wait(&rb->not_full, &rb->lock);
    rb->data[rb->tail] = it;
    rb->tail = (rb->tail + 1) % rb->capacity;    // wrap around
    rb->count++;
    pthread_cond_signal(&rb->not_empty);         // wake a consumer
    pthread_mutex_unlock(&rb->lock);
}

item_t rb_pop(ringbuf_t *rb) {
    pthread_mutex_lock(&rb->lock);
    while (rb->count == 0)                       // empty: sleep
        pthread_cond_wait(&rb->not_empty, &rb->lock);
    item_t it = rb->data[rb->head];
    rb->head = (rb->head + 1) % rb->capacity;
    rb->count--;
    pthread_cond_signal(&rb->not_full);          // wake a producer
    pthread_mutex_unlock(&rb->lock);
    return it;
}

size_t rb_count(ringbuf_t *rb) {
    pthread_mutex_lock(&rb->lock);
    size_t c = rb->count;
    pthread_mutex_unlock(&rb->lock);
    return c;
}

int rb_try_pop(ringbuf_t *rb, item_t *out) {
    pthread_mutex_lock(&rb->lock);
    if (rb->count == 0) { pthread_mutex_unlock(&rb->lock); return 0; }
    *out = rb->data[rb->head];
    rb->head = (rb->head + 1) % rb->capacity;
    rb->count--;
    pthread_cond_signal(&rb->not_full);
    pthread_mutex_unlock(&rb->lock);
    return 1;
}
