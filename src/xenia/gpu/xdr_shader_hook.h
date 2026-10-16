/**
 * XeniaDestiny (SC-B, PLAN_SHADERS): --xdr_shader_hook=<spec>[;<spec>...] binds a handler to guest
 * functions of the title (the x64 JIT calls it in the function's prolog, cpu/xdr_trace RegisterHook)
 * that reads a shader's microcode out of the guest registers / memory and pushes it to the shader
 * intake (xdr_shader_intake.h), so the pipeline cache loads it, and builds the hinted pipelines that
 * use it, before any draw. The grammar is in XeniaDestiny/research/release/shaders/NOTES_SC_B.md.
 */
#ifndef XENIA_GPU_XDR_SHADER_HOOK_H_
#define XENIA_GPU_XDR_SHADER_HOOK_H_

namespace xe {
namespace gpu {
namespace xdr_shader_hook {

// Parses the cvar and registers the handlers; once per process, before the guest runs.
void Install();

}  // namespace xdr_shader_hook
}  // namespace gpu
}  // namespace xe

#endif  // XENIA_GPU_XDR_SHADER_HOOK_H_
