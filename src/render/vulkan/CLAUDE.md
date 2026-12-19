# render/vulkan/

The engine's own Vulkan 1.3 renderer (volk, VMA, vk-bootstrap, dynamic rendering, synchronization2). Design: `docs/architecture/renderer.md`.

- Every Vulkan call goes through volk (`-DVK_NO_PROTOTYPES`).
- Barriers are written by hand per pass through `ImageState` (images) and `bufferBarrier` (buffers), each with a comment saying why.
- Validation layers stay on in debug builds and must report nothing. The callback skips only `rw_luma_history` (a bug in AMD's FSR DLL).
- Pipelines are compiled through `PipelineCompiler` (a thread per core; the loading screen counts them).
- Golden images catch any change to the picture; run or save them only when the user asks (`golden` skill).

## `VulkanRenderer`'s files

One class, declared in `vulkan_renderer.h`, defined in a file a job, so a change compiles that job alone (4 to 8 s; the whole took 16). A function goes in its job's file, a helper in the anonymous namespace of the one file using it, else in `vulkan_renderer_parts.h`. A change to `vulkan_renderer.h` compiles them all.

| File | Holds |
|---|---|
| `vulkan_renderer.cpp` | Start and end, formats checked, frames in flight, ImGui's backend, getters |
| `_pipelines` | The scene's layout, every pipeline, ray tracing's start |
| `_targets` | Samplers, shadow atlas, glass maps, fixed and screen-sized textures, display output |
| `_frame` | A frame begun, submitted or given up, GPU timings, the loading screen, `render` |
| `_draw_scene` | `drawScene` |
| `_records` | The scene's buffers, sky grid, terrain heights, atmosphere, light clusters |
| `_shadows` | Shadow draws, still shadow copies, glass shadows |
| `_passes` | Prepass, main pass, transparent, probes' and planar captures, debug views, tone mapping |
| `_batches` | Draw calls: batches, pools and meshes bound, placed plants' views |
| `_readback` | Culling results read back, compared with the CPU's |
| `_capture` | Golden captures |
| `_meshes`, `_cloth` | Uploads and shapes shown; GPU cloth's work and read-backs |
