# Firmware update signing keys

Over-the-air (OTA) updates are signed. The device installs an image only if its
signature checks out against a public key compiled into the firmware it is
already running, and only after you confirm on the device. This page explains
where the keys live, how to back them up, how to rotate them and what to do if
the private key leaks. It covers AgentDeck 1.5.0 (audit finding N-8).

## The two halves

| Half | Where | Who needs it |
| --- | --- | --- |
| Private key (ECDSA P-256, PEM) | `~/.config/agentdeck/ota_signing_key.pem` on the machine that builds and signs releases. Mode `0600` (folder `0700`). **Not encrypted:** no passphrase. | Only the signer. Never commit it, never copy it to the device or a server. |
| Public key | `firmware/src/app/ota_pubkey.h` (`kOtaPublicKeyPem`), committed and compiled into every image. | Everyone who builds the firmware. |

`tools/ota.py` signs the message `"agentdeck-ota\n" + version + "\n" +
sha256(image)` with the private key (`openssl dgst -sha256 -sign`) and sends the
base64 DER signature in `X-Firmware-Signature`. The device checks it before it
asks you to confirm. A firmware built without a public key refuses all OTA
updates.

Create the pair once per signing machine:

```bash
python3 tools/ota.py --keygen
```

This writes the private key and regenerates `ota_pubkey.h`. It refuses to run
if a key already exists. A new public key only reaches a device by USB
flashing or by a signed OTA (rotation, below).

Because the private key is not encrypted, anyone who can read your home folder
(malware, a stolen unencrypted laptop, a backup) can sign firmware that your
devices will accept. Keep the signing machine's disk encrypted, and keep the key
off shared machines.

## Back up the key

If you lose the private key, devices can no longer be updated over the air:
each one then needs a USB flash with a new key. Keep one offline copy.

```bash
openssl ec -in ~/.config/agentdeck/ota_signing_key.pem -aes256 -out ota_signing_key.backup.pem
```

That asks for a passphrase and writes an **encrypted** copy. Store it somewhere
offline (a USB stick in a drawer, a password manager's file attachment). To
restore it:

```bash
openssl ec -in ota_signing_key.backup.pem -out ~/.config/agentdeck/ota_signing_key.pem
```

```bash
chmod 600 ~/.config/agentdeck/ota_signing_key.pem
```

Check a restored key matches the firmware: the output of
`openssl ec -in ~/.config/agentdeck/ota_signing_key.pem -pubout` must equal the
PEM lines in `firmware/src/app/ota_pubkey.h`.

## Rotate the key (planned change, old key still safe)

The device trusts only the public key in the firmware it's running, so a new key
reaches it inside an update signed with the **old** key. `tools/ota.py` always
signs with `~/.config/agentdeck/ota_signing_key.pem`, so leave the old key there
until the end.

1. Make the new key next to the old one:

   ```bash
   openssl ecparam -name prime256v1 -genkey -noout -out ~/.config/agentdeck/ota_signing_key.new.pem
   ```

   ```bash
   chmod 600 ~/.config/agentdeck/ota_signing_key.new.pem
   ```

2. Put the new public key into the firmware (this uses the same header writer as
   `--keygen`):

   ```bash
   python3 -c "import subprocess, sys; sys.path.insert(0, 'tools'); import ota; ota.write_pubkey_header(subprocess.run(['openssl', 'ec', '-in', ota.KEY_PATH.replace('.pem', '.new.pem'), '-pubout'], check=True, capture_output=True, text=True).stdout)"
   ```

3. Bump `version` in `firmware/platformio.ini`, build, and send the update. It is
   signed with the old key, which every device still trusts:

   ```bash
   cd firmware && pio run -e tdeck
   ```

   ```bash
   python3 tools/ota.py
   ```

   Confirm on the device and wait for `ota.py` to report the new version as
   healthy. If it rolled back, the device still has the old public key: fix the
   problem and repeat this step.
4. Repeat step 3 for every device. Only when all of them run the new image,
   make the new key current and keep the old one as an encrypted backup until
   you're sure no device still needs it:

   ```bash
   mv ~/.config/agentdeck/ota_signing_key.pem ~/.config/agentdeck/ota_signing_key.old.pem
   ```

   ```bash
   mv ~/.config/agentdeck/ota_signing_key.new.pem ~/.config/agentdeck/ota_signing_key.pem
   ```

5. Commit the new `ota_pubkey.h`. From now on `ota.py` signs with the new key.

## If the private key is compromised

Assume whoever has it can push firmware to your devices, still subject to the
on-device confirmation (Y or a 1 s hold) and to reaching the device's API.
Don't rotate over the air: an attacker can do the same. Instead:

1. Move the old key out of the way and make a new pair:

   ```bash
   mv ~/.config/agentdeck/ota_signing_key.pem ~/.config/agentdeck/ota_signing_key.compromised.pem
   ```

   ```bash
   python3 tools/ota.py --keygen
   ```

2. Build and **flash every device over USB**:

   ```bash
   cd firmware && pio run -e tdeck -t upload
   ```

3. Commit the new `ota_pubkey.h`, and delete the compromised key once every device
   is reflashed.

Until a device is reflashed, decline any update prompt you didn't start.

**USB flashing bypasses signing.** The ESP32-S3 has no Secure Boot enabled in
this firmware, so anyone with physical access and a USB cable can flash any
image, signed or not. OTA signing protects updates over the network only. That
is also why a USB reflash is enough to recover from a leaked key.

## Plan: separate keys and Secure Boot

These are not in 1.5.0. They are the planned answer to the rest of N-8.

- **Separate development and production keys.** Development builds (including
  the `tdeck-badimage` rollback test image) are signed with a per-developer key
  that lives on the developer's machine. Release images are signed with a
  production key kept offline (a passphrase-encrypted key on a machine used
  only for signing, or a hardware token/HSM), and only release images carry the
  production public key. A device running release firmware then never accepts a
  development build over the air.
- **Passphrase or hardware-backed signing.** `tools/ota.py` will accept an
  encrypted key (prompting for the passphrase) or a PKCS#11 token instead of the
  plain PEM.
- **Secure Boot v2 and flash encryption.** Burn the Secure Boot v2 key digest
  into the ESP32-S3's eFuses so the bootloader only runs signed images (closing
  the USB bypass), and enable flash encryption so secrets in NVS can't be read
  off the chip. These are one-way eFuse changes, so they need a tested
  provisioning procedure and recovery plan first.
- **Anti-rollback.** With Secure Boot v2, use the ESP-IDF secure version
  (`secure_version` eFuse counter) so a device refuses to boot images older than
  a known-bad release. Today the firmware only asks for a 1 s hold before a
  downgrade; the eFuse counter would make a rollback past a security fix
  impossible.
