# HDCP on the display link

HDCP encrypts the link between the card and a monitor. amdgpu does it with
two trusted applications that run in the PSP (AMD's security processor) and
hold the keys: DTM (display topology) and HDCP. The driver never sees a key;
it tells DTM which display hangs off which encoder, carries HDCP's messages
to and from the monitor (DDC on HDMI, DPCD on DisplayPort), and asks HDCP to
start or check encryption. This port does the same, with AMD's own signed
applications from `psp_14_0_x_ta.bin`.

It does not make protected video play on macOS: FairPlay stops at the
decoder's key exchange, before the link matters (see the README's
"Not implemented yet"). It is the link half only.

Opt-in: `rdna4-hdcp=1`. Off by default.

## Milestones

1. **Load the applications** (done, card-verified 2026-12-16). After all IP
   firmware is in, as `psp_load_fw` does: `LOAD_ASD` (the PSP's driver for
   the applications), `LOAD_TA` DTM and HDCP, each with a 16 KiB shared
   buffer at `Psp::kTaShmOffset`. A `GET_SRM` to HDCP proves it runs
   commands and changes nothing. On the RX 9070 XT: sessions 0, 1, 2, every
   PSP status 0, `GET_SRM` TA status 0, SRM version 1, 48 bytes.
2. **Read each sink's HDCP capability** (read-only; done, card-verified
   2026-12-16): DisplayPort Bcaps (DPCD 0x68028), Bksv (0x68000), HDCP 2.2
   RxCaps (0x6921D); HDMI Bcaps and HDCP2Version over DDC at I2C address
   0x3a (0x74 >> 1). `RDNA4Device::probeHdcp`, in `probeEDID`. The rig's
   Samsung (DP): 1.4 and 2.2; its Lenovo (DP): 1.4 only. HDMI not run.
3. **HDCP 1.4 on a DisplayPort display**, amdgpu's `hdcp1_execution.c`:
   DTM `TOPOLOGY_UPDATE_V3` for the display (OTG, DIG front and back end,
   DDC line, encoder type), `HDCP1_CREATE_SESSION` (An, Aksv), An and Aksv
   to the sink, Bksv and R0' back, `HDCP1_FIRST_PART_AUTHENTICATION`,
   `HDCP1_ENABLE_ENCRYPTION`, `HDCP1_GET_ENCRYPTION_STATUS`. Then the link
   check every 2 s, and teardown on unplug, mode change and sleep.
4. **HDCP 2.x** (`hdcp2_execution.c`): the AKE/LC/SKE message exchange, the
   TA preparing and checking each message.
5. **HDMI**, the same over DDC.
6. **Tell macOS**: report the link's real protection level where
   IOFramebuffer asks for it. Never report protection the link does not have.

## What is where

- `src/psp.cpp`: `loadTa`, `invokeTa` (`psp_ta_load`, `psp_ta_invoke`).
- `src/amdfw.cpp`: `parseTa` (`ta_firmware_header_v2_0`).
- `src/compute.cpp`: `stageHdcp`.
- Linux reference: `lib/linux/drivers/gpu/drm/amd/display/modules/hdcp/`
  (`hdcp_psp.h` has the shared-memory layouts; compile it on the host to
  read offsets rather than counting by hand).
- The DPCD and DDC transports: `RDNA4Device::dpcdRead`/`dpcdWrite`,
  `i2cTransfer` (`src/device.cpp`).
