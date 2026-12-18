/* The APPLE and EXT explicit-flush entry points share the same guest-backed VBO
 * writeback, with offsets relative to the open range mapping.
 *
 * SLICE:types hw/arm/gles-host.c range uint8_t *data; | } GLESBuffer;
 * SLICE hw/arm/gles-host.c fn gles_buffer_bound
 * SLICE:cases hw/arm/gles-host.c range case GLES_ID_glFlushMappedBufferRangeEXT: | case GLES_SLOT_UNMAP_BUFFER:
 * PKG glib-2.0
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <glib.h>

typedef int CPUState;
typedef uint32_t GLenum;
#define GL_ARRAY_BUFFER 0x8892
#define GL_ELEMENT_ARRAY_BUFFER 0x8893
#define GLES_ELEMENT_ARRAY_BUFFER GL_ELEMENT_ARRAY_BUFFER
#define GL_INVALID_ENUM 0x0500
#define GL_INVALID_VALUE 0x0501
#define GL_INVALID_OPERATION 0x0502
#define GLES_ID_glFlushMappedBufferRangeEXT 1
#define GLES_ID_glFlushMappedBufferRangeAPPLE 2

typedef struct {
#include "types.h"
} GLESBuffer;
static struct {
    GLESBuffer *array_buffer, *element_buffer;
} gh;
static GLenum guest_error;
static uint8_t guest[32];

static int64_t gles_reject(GLenum error)
{
    guest_error = error;
    return -1;
}
static int gles_guest_rw(CPUState *cpu, uint32_t address, void *data, size_t size, bool write)
{
    assert(address >= 0x1000 && address + size <= 0x1000 + sizeof(guest));
    if (write) memcpy(guest + address - 0x1000, data, size);
    else memcpy(data, guest + address - 0x1000, size);
    return 0;
}
#include "slice.h"

static int64_t dispatch(unsigned slot, const uint32_t *a)
{
    CPUState *cpu = NULL;
    switch (slot) {
#include "cases.h"
    default: abort();
    }
}

int main(void)
{
    GLESBuffer buffer = {0};
    uint8_t data[16];
    for (unsigned i = 0; i < sizeof(data); i++) data[i] = i;
    buffer.data = data;
    buffer.size = sizeof(data);
    buffer.map_va = 0x1004;
    buffer.map_offset = 4;
    buffer.map_size = 8;
    buffer.map_access = 0x12; /* MAP_WRITE | MAP_FLUSH_EXPLICIT */
    buffer.map_range = true;
    gh.array_buffer = &buffer;

    static const unsigned slots[] = { GLES_ID_glFlushMappedBufferRangeEXT, GLES_ID_glFlushMappedBufferRangeAPPLE };
    for (unsigned i = 0; i < G_N_ELEMENTS(slots); i++) {
        memset(guest, 0, sizeof(guest));
        guest[6] = 0xa0 + i;
        guest[7] = 0xb0 + i;
        uint32_t args[] = { GL_ARRAY_BUFFER, 2, 2 };
        assert(dispatch(slots[i], args) == 0);
        assert(data[6] == 0xa0 + i && data[7] == 0xb0 + i);
        assert(data[4] == 4 && data[8] == 8);
    }
    uint32_t bad[] = { GL_ARRAY_BUFFER, 7, 2 };
    assert(dispatch(GLES_ID_glFlushMappedBufferRangeAPPLE, bad) == -1 && guest_error == GL_INVALID_VALUE);
    puts("PASS: APPLE and EXT flushes write back the selected range of the mapped VBO");
    return 0;
}
