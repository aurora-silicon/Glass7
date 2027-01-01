# J516c read-only NVMe image

For a local boot from Arch with saved Windows changes, see the
[standalone profile](standalone.md). The following recipe remains read-only.

This optional configuration boots a disposable 24 GiB Windows 7 x64 disk
image from a dedicated 32 GiB GPT partition. Aura owns the controller.
Glass7 sees one emulated IDE disk. Its writes use the normal RAM overlay
and disappear on firmware exit. The Mac still needs the USB launch host for
Aura, Mu, the trackpad firmware and the power guard. There is no new startup
volume in the Apple boot picker.

Keep the ordinary [offline lab](../../docs/j516c.md) configuration for a USB
disk. The NVMe build has no USB disk fallback. Use a fresh private build
directory and keep the generated header, disk metadata, binaries and images
outside all source trees.

## Image format

Provisioning is separate. The tools in this directory only read ordinary
files. The tested format uses 4096-byte sectors, 128 GPT entries of 128
bytes, and one partition named `Glass7` of type
`AEC21787-C39F-4275-87CC-94C8D14EB9F6`, with no flags and a 1 MiB aligned
start. The type is specific to this experimental format. Never use an ESP,
a Windows system volume or an existing Linux filesystem as the target.

| Offset in partition | Contents |
| --- | --- |
| 0 | 4096-byte seal, installed last after full image readback |
| 1 MiB | 24 GiB raw guest image including its own MBR |

Make a private file containing the first six and last five sectors of the
physical disk in that order. The primary and backup GPT must agree.
Use the same verified source image as the offline lab run.

```sh
python3.12 -B firmware/nvme/bind.py --gpt "$LAB/gpt.bin" --image "$IMAGE" \
  --image-sha256 "$SHA256" --out "$LAB/binding"
```

The seal includes the partition ID, start, image length, source SHA-256 and
the digest of the first 64 KiB of the image. A new GPT or image requires a
fresh binding. At boot Aura checks the GPT pair, seal and first 64 KiB.
Verify the entire image separately after provisioning. The boot check does
not rehash the entire payload.

## Boot and verify

Start from the public Aura source and the J516c power, diagnostic and
trackpad changes in the [hardware record](../../docs/hardware.md). Apply
the additional patch to that private source copy, then build with
`WINDOWS=1 RELEASE=1 CSM_SMC=1 CSM_BOOST=1` as in the supervised test.

```sh
git -C "$AURA" apply "$PWD/firmware/nvme/aura-nvme.patch"
cp firmware/nvme/hv_g7_disk.inc "$LAB/binding/g7_private.h" "$AURA/src/hv/windows/"
```

Keep all five Mu ANS settings off. Use the [16-core desktop
recipe](../../docs/j516c.md#processor-and-display-checks), adding `--nvme`
to both `tools/lab/session.py` and `tools/lab/guard.py`. The session still
validates the local reference image but serves only the trackpad firmware.
Use the bound Aura build for this session. Confirm that the monitor reports
an active read-only fence before Windows starts. Preserve the private
provisioning record and both firmware hashes.

After the guest has exited, confirm the SMC close, fan release and all
workers parked. Return the monitor to its proxy so it closes the NVMe
controller. Check the final monitor report before resetting the machine.
For a session with the interactive input and display checks, run

```sh
python3.12 -B tools/lab/receipt.py "$LAB/run" win7 --require-nvme \
  --require-smp-jit --cpus 16 --require-hw-mmu --require-serial-exit \
  --require-display --require-scroll > "$LAB/nvme.json"
```

The receipt checks the local open, read count, zero controller writes,
clean shutdown and absence of USB disk commands. It records the reference
image digest supplied at staging. Use the physical readback to confirm it.
