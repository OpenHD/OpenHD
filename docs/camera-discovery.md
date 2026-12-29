# Camera discovery on OpenHD Air

Keep using the existing MAVLink CAMERA_TYPE parameter on the primary and secondary camera components. There are no new OpenHD settings. Changing camera type still requires an OpenHD restart or a platform reboot. The existing primary/secondary swap setting is applied after discovery.

## At startup

Only configured USB slots trigger a scan. Native CSI, board-specific detection and IP streams continue to use their existing paths. A USB-disabled build immediately substitutes a dummy stream for any saved USB slot.

1. On Raspberry Pi and x86, check Linux USB device IDs for FLIR One and Seek Compact or Compact Pro. Request each driver service at most once per scan. Pro wins when both Seek models are present on the same scan. The shared Seek service handles one model. Its existing driver file defaults to /dev/video4. Custom settings are preserved.
2. Enumerate numeric video nodes. Query each node's own capture capabilities, restrict selection to USB or V4L2 loopback and require a recognized raw video format. Single-plane and multi-plane devices are eligible. GStreamer negotiates size and frame rate. Encoded-only devices still need a separate decoding pipeline.
3. Match FLIR/Boson and InfiRay card labels first. Assign generic devices in numeric order. Use a device number and a nonempty bus identity at most once each. A card label is a family hint, not a serial number. Two identical cameras can trade places when Linux changes their node numbers.
4. Retry every 500 ms for up to ten seconds while a slot is unfilled or a thermal match is ambiguous. An unlabelled raw camera may fill a thermal slot at timeout. Check the logged node, label and bus before relying on that assignment. Missing slots use the dummy source for this run. No fallback device number is guessed and the saved type is unchanged.

This is startup discovery. Reconnect a missing device and restart OpenHD to repeat the scan.

## Verification

Run the test_camera_discovery and test_v4l2_camera_selection targets. They use local fixtures without accessing real cameras or starting services. On target hardware check the following before release.

- Boot with a CSI camera and a USB camera. Verify that only the latter is claimed by USB discovery.
- Boot with two USB cameras and several video nodes per device. Confirm both streams, then remove one and restart. Confirm the remaining stream and dummy slot.
- Start a thermal camera late during discovery. Verify the selected label and service start count. Check palette control on supported hardware.
- Check a multi-plane or stepwise camera and an encoded-only device. Verify actual GStreamer negotiation and the first decoded frame.

Linux API references include [VIDIOC_QUERYCAP](https://docs.kernel.org/userspace-api/media/v4l/vidioc-querycap.html) and [VIDIOC_ENUM_FMT](https://docs.kernel.org/userspace-api/media/v4l/vidioc-enum-fmt.html).
