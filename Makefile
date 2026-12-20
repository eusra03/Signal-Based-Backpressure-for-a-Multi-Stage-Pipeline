CC=gcc
CFLAGS=-Wall -O2 -pthread

all: pipeline framegen test_rb

pipeline: pipeline.c ringbuf.c ringbuf.h util.h
	$(CC) $(CFLAGS) -o $@ pipeline.c ringbuf.c

framegen: framegen.c ringbuf.c ringbuf.h util.h
	$(CC) $(CFLAGS) -o $@ framegen.c ringbuf.c -lm

test_rb: test_ringbuf.c ringbuf.c ringbuf.h
	$(CC) $(CFLAGS) -o $@ test_ringbuf.c ringbuf.c

bench: pipeline
	rm -rf results && mkdir results
	for w in steady bursty; do for m in nobp bp adapt; do ./pipeline $$m $$w; done; done
	for h in 16 32 64 96; do ./pipeline bp bursty 2000 results/sweep $$h; done
	python3 plot.py

framebench: framegen
	rm -rf results/frame && mkdir -p results/frame
	for s in smooth spikes overload intensive; do for m in nobp bp; do ./framegen $$m $$s 10; done; done
	python3 plot_frame.py

gui: pipeline framegen
	python3 server.py

clean:
	rm -rf pipeline framegen test_rb results
