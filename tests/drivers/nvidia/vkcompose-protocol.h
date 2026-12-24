#pragma once
#include <stddef.h>
#include <stdint.h>
// Private snapshot is a native shared-memory Device object, not GPU memory.
// Header/descriptor/pixel dwords only; no addresses, titles, PIDs or file paths.
enum { VC_MAGIC=0x31434b4eu, VC_VERSION=1, VC_HEADER=8, VC_DESC=5,
       VC_MAX_EXTENT=128, VC_MAX_LAYERS=8, VC_MAX_BYTES=1024*1024 };
struct vc_snapshot { const uint32_t *words; unsigned width,height,layers,total; };
struct vc_stats { unsigned overlap,visible_layers,pixels; };
int vc_parse(const void *bytes,size_t size,struct vc_snapshot *out);
int vc_reference(const struct vc_snapshot *frame,uint8_t *rgba,struct vc_stats *stats);
int vc_fixture_contents(const struct vc_snapshot *frame);
