/**
 * XeniaDestiny: XDR_SHADER_SIGHTINGS=<file> appends one line per FIRST draw-time load of a shader hash:
 *   <ms since boot>\t<vs|ps>\t<hash16>\t<guest phys addr hex>\t<dwords>
 * (flushed per line, at most 20000 lines). Or --xdr_shader_sightings=<file> (the env wins).
 */
#ifndef XENIA_GPU_XDR_SHADER_SIGHTINGS_H_
#define XENIA_GPU_XDR_SHADER_SIGHTINGS_H_

#include <cstdint>

namespace xe {
namespace gpu {
namespace xdr_sightings {

bool Enabled();
void Record(bool pixel, uint64_t hash, uint32_t guest_address, uint32_t dwords);

}  // namespace xdr_sightings
}  // namespace gpu
}  // namespace xe

#endif  // XENIA_GPU_XDR_SHADER_SIGHTINGS_H_
