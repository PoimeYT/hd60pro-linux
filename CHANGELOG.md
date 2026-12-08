# Changelog

## Unreleased

First public version of the userspace driver.

- Card bring-up over VFIO: mailbox, firmware handshake (version 1.11), I2C
  and GPIO tunnelling.
- MST3367 HDMI receiver: reset, initialisation, format detection from
  Elgato's mode table, colour-space conversion.
- Raw 1080p60 capture into v4l2loopback, measured at 60.00 fps with no
  dropped frames; delivery follows the card's buffer index registers.
- 48 kHz stereo audio exported as the PipeWire source "HD60 Pro Audio".
- IT6612 HDMI OUT passthrough with EDID, infoframes, audio and HDCP
  (HDCP untested); wakes displays that drop hot-plug in standby.
- Signal detection and HDMI OUT run on a separate thread from frame delivery.
- Four-buffer DMA ring, with a single-buffer fallback when the locked-memory
  limit is low.
- Protocol documentation in docs/PROTOCOL.md.

### Safety and bug fixes

- The card is found by PCI ID instead of assuming `0000:05:00.0`; every
  command verifies the device is an HD60 Pro (sysfs and config space) before
  touching it, and unknown commands no longer open the card at all.
- New `check` command reports the IOMMU, IOMMU-group, binding and access state
  without touching the card. The "group not viable" message no longer tells
  you to bind the other devices in the group to `vfio-pci`.
- `run` and `capture` always stop the card, unload the PipeWire module and
  free the DMA buffers on SIGINT/SIGTERM/SIGHUP/SIGQUIT and on every error
  path; SIGPIPE no longer kills the driver; an error exit of `run` no longer
  hangs waiting for the monitor thread.
- Leftover `module-pipe-source` instances from a killed run are removed at
  start. The audio FIFO moved from `/tmp` to `$XDG_RUNTIME_DIR` and is checked
  to be a FIFO.
- `run` defaults to `/dev/video60` and refuses devices that are not
  v4l2loopback outputs; a failed format set no longer double-closes the file
  descriptor.
- Modes larger than the card's video buffer (2048x1536, 2048x2048) are no
  longer captured (they read past the buffer); HDMI OUT still works for them.
- I2C/GPIO results are read under the mailbox lock (the monitor thread could
  read another command's result).
- `capture` no longer crashes when an output file cannot be created.
- Bounds checks in the EDID data-block parser and on GPIO pin numbers.
- After a suspend or hibernation the card has been power-cycled and its
  firmware has forgotten everything; `run` used to keep going and report "no
  signal" forever. It now notices the sleep and exits with an error so
  systemd restarts it and the card is set up again.
- The card's legacy interrupt line was left unmasked with no handler: vfio-pci
  clears the card's INTx-disable bit, and an interrupt stayed asserted until
  the next poll. On a line shared with another device the kernel could switch
  the whole line off. The line is now registered with vfio-pci and kept
  masked; the driver refuses to run if that is not possible.
- A card that dropped off the bus (all-ones reads) made every mailbox command
  look complete, so the driver kept sending commands to a dead device. It is
  now detected (and confirmed through config space), the card is no longer
  touched and `run` exits.
- **Machine lock-ups.** The card never comes back from the D3hot power state
  ("not ready ... after PM D3hot->D0") and the machine locks up waiting for
  it. Three things put it there: vfio-pci's default reset when the card is
  opened or closed (a D3hot round trip), vfio-pci powering idle devices down,
  and system suspend. Now `hd60pro-bind` switches the card's reset methods
  off and refuses to bind unless vfio-pci keeps idle devices powered
  (`disable_idle_d3=1`, installed in `/etc/modprobe.d/hd60pro-vfio.conf`), and
  `hd60pro-sleep.service` stops the driver and releases the card from
  vfio-pci before suspend and hibernation (binding it again afterwards). If
  the card cannot be released the suspend is refused.
- With resets off, vfio-pci still bus-resets the card on the last close,
  which stops its firmware until the next restart. `run` now keeps the card
  open in a small keeper process and does its work in a forked worker; after
  an error or crash the keeper switches DMA off, removes the worker's buffer
  mappings and starts a new worker, without closing the card. The service no
  longer restarts through systemd.
- The card's DMA engine keeps writing for a while after bus mastering is
  switched off, and removing its buffers while it still writes floods the
  IOMMU with faults until the machine locks up (seen when a worker was killed
  mid-stream). The card's buffers are now only unmapped after it has
  confirmed STOP; otherwise they stay mapped and the card is closed, so the
  kernel resets it first.
- The driver is now the system service `hd60pro.service`, running as the
  installing user from boot to shutdown (`hd60pro service`), so logging out no
  longer closes the card. Its status file and audio FIFO live in
  `/run/hd60pro`; the new user service `hd60pro-audio.service`
  (`hd60pro audio-bridge`, which never touches the card) turns the audio into
  the PipeWire input "HD60 Pro Audio" in the session and reconnects when the
  driver restarts. The app follows the system service. The installer removes
  the old per-login unit and memory-limit drop-in.
- Bus mastering is no longer enabled when the card is opened, only when the
  driver registers its DMA buffers: the firmware still held DMA addresses
  from an earlier session and wrote to them as soon as it could (the IOMMU
  blocked it).
- The driver service has `TimeoutStopSec=10`, `MemoryMax=256M` and
  `TasksMax=32`.
- `tools/stepwise-test.sh` brings the card up step by step with every step
  and the kernel log synced to disk first, to find what froze a machine.
- The README recommends `intel_iommu=on iommu=pt`, so enabling the IOMMU
  leaves every other device on direct mapping.
- When the input resolution changes while another program still has the
  camera open, v4l2loopback keeps the old size and `run` used to exit. It now
  keeps HDMI OUT running, reports `device_busy` and starts capturing as soon
  as the camera is released.

### Install

- `system/install.sh` / `system/uninstall.sh`: boot-time vfio-pci binding
  (`hd60pro-bind`, HD60 Pro only, refuses shared IOMMU groups), v4l2loopback
  camera at `/dev/video60`, locked-memory limit, and a systemd user service
  that starts the driver at login.

### App

- Qt 6 companion app (`app/`): live preview, one-button recording through
  ffmpeg with presets, headphone listening through `pw-loopback` with a
  volume slider, system tray, single instance, settings dialog.
- The driver writes its state to `$XDG_RUNTIME_DIR/hd60pro.status` for the app.
- Recording failed with "Device or resource busy" whenever the preview was on
  screen: v4l2loopback lets only one program stream from the camera at a time.
  The preview now pauses while recording and comes back afterwards.
- Shows the driver's new `device_busy` state instead of falling back to "The
  driver is starting".
