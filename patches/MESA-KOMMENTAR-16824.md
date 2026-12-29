# Kommentar für Mesa #16824 (bereit zum Einfügen, Stand 29.12.2026)

Ziel: https://gitlab.freedesktop.org/mesa/mesa/-/issues/16824 — als Kommentar, KEINE neue Meldung.
Grund: #16824 beschreibt denselben Hänger (VCN 4.0.5, linux-firmware 20261019), !46500
„radeonsi: clear the VCN encoder session buffer“ schlug denselben Fix vor und wurde am
19.11.2026 ungemergt geschlossen; auf `main` ist `enc->si` weiter ohne `SI_RESOURCE_FLAG_CLEAR`
(`radeon_vcn_enc.c`, `radeon_enc_begin_frame`). Die devcoredumps gibt es nicht mehr (29.12. gelöscht).

Alles ab der Linie unten einfügen.

---

Independent confirmation on a different chip, plus measurements that may help with !46500 (closed without merge).

**System:** Ryzen 9 8945HS, Radeon 780M (Phoenix, PCI 1002:1900, VCN 4.0.2, VCN firmware 0x09118037), kernel 7.3.5 (CachyOS), linux-firmware 20261019, Mesa 26.2.7 (Flatpak GL.default 25.08-extra and an own build) and 26.3.1 (Arch), libva 2.24, FFmpeg 7.1.5 `h264_vaapi` (CBR, low delay, no B-frames, 1280x720 and 1920x1080).

Same picture as here: `[mmhub] page fault ... Faulty UTCL2 client ID: VCN` on the first `OP_ENCODE` of a freshly initialised session, `ring vcn_unified_0 timeout`, ring reset, then radeonsi aborts the process ("The CS has cancelled because the context is lost"). A second timeout often hits an unrelated process that was encoding at the same time (Sunshine, ffmpeg).

**No resolution change is needed here.** Two ways to trigger it, without any other GPU load:

1. Two `h264_vaapi` encoders on **one** VADisplay in one process, closed and reopened in turn (close, open, encode a few frames; both interleaved). Hangs after 10–26 session opens. With one VADisplay per encoder, or a single encoder, 180–360 opens pass.
2. An OpenGL application in the same process (Qt Quick, new texture per video frame) that opens an `h264_vaapi` encoder: hangs on the first encoded frame in 3 of 4 runs. With Qt on the software or Vulkan backend: no hang.

In all nine devcoredumps the hung job was `OP_SET_SPEED_MODE` (or `..._BALANCE_MODE`) + `OP_ENCODE`, task id 2 — the first IDR of a new session — and every address in the IB was a valid GPU address. Fault addresses were `0x0` + offset (0x0, 0xfff000, 0xf54000, 0xfbd000) or values that look like pixel data (0x59593f3f3000, 0xbfbf9ca5a000, 0x73738d8d8000), which fits stale pool memory in the session info buffer being followed as a pointer.

**Mesa 26.2.7 from source with switchable test patches, reproduction 1** (session opens until the hang, 360 = run completed):

| Variant | Result |
| --- | --- |
| unmodified | hang after 26 / 18 opens |
| video surfaces `PIPE_BIND_SHARED` (as in 26.3) | hang after 10 opens |
| `si_vid_create_buffer`: `PIPE_BIND_SHARED` (no reuse, no suballocation) | 360, 360 |
| `si_vid_create_buffer`: `SI_RESOURCE_FLAG_CLEAR` for all buffers | 360 |
| `SI_RESOURCE_FLAG_CLEAR` only for buffers <= 128 KiB (= session info) | 360 |
| `SI_RESOURCE_FLAG_CLEAR` only for buffers > 128 KiB (DPB) | hang after 10 opens |

Reproduction 2 with the VA driver loaded as a separate build (its own `amdgpu_winsys` instance, so no buffers shared with GL): 12 of 12 runs without a hang, patched or not.

So on VCN 4.0.2 as well, clearing exactly the session info buffer is what makes the difference — the one-line change from !46500:

```diff
    if (!enc->si) {
       enc->si = si_vid_create_buffer(enc->screen, PIPE_USAGE_DEFAULT,
-                                     PIPE_RESOURCE_FLAG_UNMAPPABLE, 128 * 1024);
+                                     PIPE_RESOURCE_FLAG_UNMAPPABLE | SI_RESOURCE_FLAG_CLEAR,
+                                     128 * 1024);
```

We have shipped a VA driver with this change in our application since late November; no hang has been reported since. Even if the firmware is what follows the stale data, a zeroed buffer is what a fresh kernel allocation would give, and the decoder already clears its context buffers (`si_vid_clear_buffer()`). Could !46500 be reconsidered, or is a firmware fix planned that makes it unnecessary?

Possibly related: drm/amd#3201, mesa#10541, drm/amd#2563.
