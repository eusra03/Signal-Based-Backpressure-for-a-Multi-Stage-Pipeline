#include <stdio.h>
#include "ringbuf.h"

#define N 100000
ringbuf_t rb;

void *producer(void *arg) {
    for (int i = 0; i < N; i++) {
        item_t it = { .id = i, .t_created_ns = 0 };
        rb_push(&rb, it);
    }
    return NULL;
}

void *consumer(void *arg) {
    for (int i = 0; i < N; i++) {
        item_t it = rb_pop(&rb);
        if (it.id != i) { printf("ORDER ERROR at %d\n", i); return NULL; }
    }
    printf("OK: %d items passed in order\n", N);
    return NULL;
}

int main(void) {
    rb_init(&rb, 8);   // tiny buffer, so threads must wait a lot
    pthread_t p, c;
    pthread_create(&p, NULL, producer, NULL);
    pthread_create(&c, NULL, consumer, NULL);
    pthread_join(p, NULL);
    pthread_join(c, NULL);
    rb_destroy(&rb);
    return 0;
}
