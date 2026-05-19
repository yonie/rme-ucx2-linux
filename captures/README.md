# USB captures

usbmon URB traces from the RME Fireface UCX II. The text format is
`/sys/kernel/debug/usb/usbmon/<N>u` where `<N>` is the USB bus number
the device is on (find with `lsusb | grep 2a39`).

Canonical captures are committed; everything else is `.gitignore`d. To
record a fresh capture:

```
./scripts/capture.sh init-cold     # records 1s of bus traffic
```

Each committed capture file is paired with a description of how it was
produced, so it can be regenerated.
