# Unity Metal + Adreno 840 Compatibility PoC (`Muse Dash`)

Reference runtime compatibility dylib (`unity_metal_compat.c`) documenting three GPU root causes discovered while bringing up Unity Metal (*Muse Dash*, `musedash.app`) on iDroid (`reims-vgpu` / `metal2vulkan`) with a Qualcomm **Adreno 840** (`5143:44050a31`), plus an audio-session note.

## Findings

### 1. `MTLAIR` (v1) shader archives rejected with `Container(BadMagic)`
Unity Metal passes Apple `MTLCompilerService` `MTLAIR` (version `1`) blobs into `-[RgfxMetalDevice newLibraryWithData:error:]` instead of standard `MTLB` archives. `metal2vulkan` rejects them with `Container(BadMagic)`.

- **PoC fix**: Parse the `MTLAIR` v1 section/function table, extract each embedded LLVM bitcode stream (`0x0b17c0de`), compute SHA-256 (`HASH`), and repack into a standard `MTLB` container before forwarding to `newLibraryWithData:error:`.
- **Upstream target**: Support `MTLAIR` v1 parsing directly in `metal2vulkan` / `reims-vgpu`.

### 2. `Depth32Float` (252) + `Stencil8` (253) pipeline refusal
Unity creates `MTLRenderPipelineDescriptor` objects with both `depthAttachmentPixelFormat = 252` (`Depth32Float`) and `stencilAttachmentPixelFormat = 253` (`Stencil8`), which `metal2vulkan` rejects with:
```
Unsupported(RenderPipeline { kind: DepthStencilFormats })
```

- **PoC fix**: Strip `stencilAttachmentPixelFormat` (and paired depth format where needed) on `MTLRenderPipelineDescriptor` and `MTLDepthStencilDescriptor`.
- **Upstream target**: Support separate `Depth32Float` + `Stencil8` (or map to `VK_FORMAT_D32_SFLOAT_S8_UINT`) in `metal2vulkan`.

### 3. Adreno 840 `vkQueueSubmit2 (ERROR_DEVICE_LOST)` on color-less depth-only render pass
Even after stripping `stencilAttachment` (`253 -> 0`), serializing every command buffer with `[cb waitUntilCompleted]`, and skipping all game shader draws, Unity's **color-less depth-only render pass** (`colorAttachments[0].texture == nil`, `depthAttachment.texture = Depth32Float (252)`, `loadAction = DontCare/Clear`, `storeAction = DontCare/Store`) triggers `vkQueueSubmit2 (ERROR_DEVICE_LOST)` on Adreno 840 (`5143:44050a31`).

With all draws skipped, the single in-flight command buffer at the moment of `ERROR_DEVICE_LOST` in `gpu-host` contained only:
```
encoder 1: depth texture 0x700000003d5
```

- **PoC fix**: When `renderCommandEncoderWithDescriptor:` receives `!colorAttachments[0].texture && (depthAttachment.texture || stencilAttachment.texture)`, bind a 1×1 `BGRA8Unorm` `RenderTarget` dummy texture to `colorAttachments[0]` (`DontCare`/`DontCare`) and strip `depthAttachment` / `stencilAttachment`.
- **Result**: `ERROR_DEVICE_LOST` drops to zero and *Muse Dash* renders smoothly.
- **Upstream target**: Investigate Vulkan render pass / subpass emission for color-less depth-only passes on Qualcomm Adreno 840 in `metal2vulkan`.

### 4. Audio note (`AVAudioSessionCategorySoloAmbient`)
Unity iOS defaults to `AVAudioSessionCategorySoloAmbient`, which obeys the iOS ring/silent switch. Because iDroid maps Android's `RINGER_MODE_SILENT` / `RINGER_MODE_VIBRATE` to the iOS silent switch (`MainActivity.java`, `#1103`), games using `SoloAmbient` are muted whenever the Android phone is in Vibrate/Silent mode. Switching Android to Normal ringer mode (or overriding the category to `AVAudioSessionCategoryPlayback` as in the PoC) restores audio immediately.
