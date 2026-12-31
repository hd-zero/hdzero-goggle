/*
 * The CPU cache and the capture buffers.
 *
 * The video input (DMA) writes the capture buffers and the encoders read them, both past the
 * CPU's caches, while the media library maps the buffers cached for the program, and does
 * nothing about it. So whoever works on a frame with the CPU has to flush it (write its cache
 * lines out to memory and drop them)
 *   - before the first read: the CPU may fetch lines ahead at any time, so some may have come
 *     back since the last flush, from before the input captured this picture;
 *   - after the last write, before an encoder reads the frame.
 *
 * Allwinner's ION driver has a call for that, which takes addresses in the program's memory.
 * It works on all caches of both cores, and by whole lines: the ends of a range need not be
 * aligned. But an address that is not mapped is not an error it returns: the kernel then kills
 * the calling thread. Only ever pass ranges inside a frame.
 */
#ifndef FRAME_CACHE_H
#define FRAME_CACHE_H

#include <stdbool.h>
#include <stddef.h>

/* Returns a descriptor for the other two, or -1 (errno says why). */
int frame_cache_open(void);
void frame_cache_close(int fd);

/* Write the cache lines of [start, start + size) out to memory and drop them. False when the
   driver refuses (errno says why). */
bool frame_cache_flush(int fd, const void *start, size_t size);

#endif
