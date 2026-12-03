# Fingerprint template sync (registration device)

Status: **experimental — server side, registration-device upload (Phase B),
and scanner install (Phase C) implemented. Upload validated on hardware
2026-12-02 (797-byte protected blob stored from scanner 1000000008); the
install loop is not yet hardware-validated.**

The goal is enrolling each faculty member **once** on a dedicated registration
scanner and distributing the captured sensor template to every other paired
scanner, instead of enrolling separately on each classroom device. The
transfer mechanism was validated on the bench first; see the
[template transfer PoC guide](./TEMPLATE_TRANSFER_POC.md).

## Design decisions

- **Coexist**: on-scanner enrollment remains available as a fallback. The
  registration device is simply the administrator-selected enrollment scanner
  (`fingerprint_enrollment_scanner`, migration `015`) and uses the existing
  prepare → authorize → operation → claim → finish protocol unchanged.
- **All-devices distribution**: every paired scanner eventually receives every
  template. Sensor capacity is 300 per module on the validated hardware; with
  roughly 300 faculty the fleet is at capacity, so monitor slot usage. A
  per-room distribution policy can be added later if the faculty count grows.
- **Blobs are retained** in the database (encrypted) so a replaced or newly
  added scanner can be provisioned without re-enrolling anyone.
- A distributed template occupies the **same globally unique slot number**
  (`fingerprint_templates.template_identifier`) on every scanner, so the
  existing `/api/device/fingerprint/scan` resolution works unchanged.

## Data model (migration `052_fingerprint_template_sync.sql`)

| Table | Purpose |
|-------|---------|
| `fingerprint_template_blobs` | One encrypted blob per template: `blob_id` (GUID used in the encryption AAD), `protected_template` (AES-GCM output), `source_device_id`, `created_utc`. Cascades with the template row. |
| `fingerprint_template_installs` | One row per `(template, device)` confirming a scanner stored the template in its sensor flash. |
| `fingerprint_template_device_bindings` | Primary key widened from `fingerprint_template_id` to `(fingerprint_template_id, device_id)` so one template can legitimately match on several scanners. Scan matching requires a binding row for the scanning device (or no bindings at all, for legacy rows). |

Blobs are encrypted at rest by `FingerprintTemplateProtector` (AES-256-GCM,
format version byte + 12-byte nonce + 16-byte tag) with associated data
binding each blob to its teacher ID and blob GUID, so a blob cannot be
re-attributed to a different person even with database access.

## Endpoints

Four challenge/HMAC endpoint pairs follow the fingerprint-deletion pattern:
`POST /api/device/fingerprint/template/{action}/challenge` then
`POST /api/device/fingerprint/template/{action}` for `action` in `upload`,
`sync`, `fetch`, `confirm`. All of them require:

- the fleet API key (`X-Device-Api-Key`),
- the per-scanner enrollment key (HMAC tag per `EnrollmentMessageAuthentication`),
- a fresh single-use challenge issued for purpose `template_{action}`,
- HTTPS outside the Development environment,
- an active, paired device (distribution actions additionally require no
  pending fingerprint wipe).

Request JSON shape:

```json
{
  "deviceId": "…", "templateId": 0, "slot": 0, "template": null,
  "challenge": "<64 hex>", "clientNonce": "<64 hex>", "tag": "<64 hex>"
}
```

Canonical request bodies (ASCII, newline-terminated) and signed response
bodies (`{ "body": "…", "tag": "…" }`):

| Action | Request body | Response body |
|--------|--------------|---------------|
| `upload` | `{slot}\n{templateBase64}\n{nonce}\nupload\n` | `{templateId}\n{slot}\n{nonce}\nstored\n` |
| `sync` | `{nonce}\n` | `{nonce}\nnone\n`, `{nonce}\n{templateId}\n{slot}\npending\n`, or `{nonce}\n{slot}\nremove\n` |
| `fetch` | `{templateId}\n{slot}\n{nonce}\nfetch\n` | `{templateId}\n{slot}\n{templateBase64}\n{nonce}\ntemplate\n` |
| `confirm` | `{templateId}\n{slot}\n{nonce}\nconfirmed\n` | `{templateId}\n{slot}\n{nonce}\ninstalled\n` |
| `clear` | `{slot}\n{nonce}\nremoved\n` | `{slot}\n{nonce}\ncleared\n` |

The tag covers `SmartClassAC-enroll-v1`, the direction (`request`/`response`),
device ID, purpose, challenge, and the SHA-256 of the exact body — identical
to the other authenticated device protocols.

### Authorization rules

- **`upload`** (flag `EnrollmentSecurity:EnableTemplateUpload`): only the
  device whose binding finalized an enrollment may upload the template for
  that slot, as a Base64 payload of 32–2048 plaintext bytes. Re-uploading
  replaces the blob and deletes other devices' install and binding rows,
  which forces redistribution (this propagates replacements automatically).
- **`sync` / `fetch` / `confirm`** (flag
  `EnrollmentSecurity:EnableTemplateDistribution`): a scanner discovers one
  pending template at a time, downloads the plaintext inside the signed
  response, and — after a checked `DownChar` + `Store` on its sensor —
  confirms. Confirmation idempotently records the install and inserts the
  device binding that permits attendance matching on that scanner. Blocked
  slots, inactive teachers, and scanners with a pending wipe are excluded.

## Setup

1. Apply migration `052` (automatic at portal startup).
2. Generate and store the blob encryption key **once**. It is separate from
   `EnrollmentSecurity:MasterKey`. Development User Secrets shown; use
   protected configuration with `__` names elsewhere:

   ```powershell
   $key = New-Object byte[] 32
   [System.Security.Cryptography.RandomNumberGenerator]::Create().GetBytes($key)
   dotnet user-secrets set "EnrollmentSecurity:TemplateStorageKey" ([Convert]::ToBase64String($key)) --project .\SmartClassAC.csproj
   Remove-Variable key
   ```

   Never regenerate an in-use key: stored blobs become permanently
   undecryptable and every faculty member must re-enroll. Back the key up
   with the same care as the master key.
3. When firmware support exists, enable the flags:

   ```powershell
   dotnet user-secrets set "EnrollmentSecurity:EnableTemplateUpload" "true" --project .\SmartClassAC.csproj
   dotnet user-secrets set "EnrollmentSecurity:EnableTemplateDistribution" "true" --project .\SmartClassAC.csproj
   ```

   To disable, repeat with `"false"`.

## Firmware: registration-device upload (Phase B)

Firmware source `1.6.68` adds the post-enrollment upload as an opt-in build;
source `1.6.69` enables it by default (matching how enrollment writes were
rolled out). To build a scanner **without** the upload path, add an Arduino
CLI build property (keep any other required extra flags in the same property):

```text
--build-property "compiler.cpp.extra_flags=-DTEMPLATE_UPLOAD_ENABLED=0"
```

Behavior:

- After a freshly confirmed enrollment (`EnrollmentStep::Outcome::Written`),
  the scanner loads the template back from the just-written flash slot
  (`LoadChar`) and uploads it via `UpChar`, so the uploaded bytes are exactly
  what the sensor stored — not whatever remained in the capture buffers.
- Every sensor data packet checksum is validated
  (`EnrollmentSensor::CheckedSensor::upChar`); template length is taken from
  the stream (32–2048 bytes accepted, 768 observed) rather than assumed.
- The upload uses the `template_upload` challenge/HMAC protocol and verifies
  the signed `…\nstored\n` receipt (`template_upload.h`,
  `TemplateUploadAdapter`).
- Upload failure is logged and never affects the completed enrollment;
  resumed recoveries do not re-upload. The server accepts a retried upload
  from the same bound scanner. Registration firmware 1.0.2 can retry a failed
  upload over USB serial with `SC-UPLOAD-RETRY <slot>`. Use the slot reported
  by the failed enrollment on that same registration scanner. The command
  reads the stored template and logs the HTTP status if upload fails.
  Failed uploads are retried manually.
- Template bytes are zeroized in RAM after the attempt.

## Firmware: dedicated registration device

[`esp32/registration/registration.ino`](../esp32/registration/registration.ino)
is a standalone, headless firmware for the dedicated registration station:
an ESP32 devkit plus the AS608-family sensor only (GPIO16/17), with an
external admin-facing status LED on GPIO13 (mirrored on the onboard GPIO2
LED) — no LCD, keypad, DHT, IR, GSM, buzzer or relay. Open the folder in the
Arduino IDE (board: ESP32 Dev Module) and upload. The shared protocol headers
are mirrored into the sketch folder by
`esp32\registration\sync-shared-headers.ps1`; after editing any of
those headers in `esp32\smartclass`, rerun the script so the copies stay
identical before building.

LED signals (GPIO13 + onboard):

| Pattern | Meaning |
|---|---|
| Off | WiFi/server unavailable or device unpaired |
| Slow heartbeat | Idle, ready for the next authorized enrollment |
| Solid ON | Place (or keep) the finger on the sensor |
| Off mid-capture | Lift the finger between the two placements |
| 3 short blinks | Enrolled and template uploaded — fully done |
| 2 long blinks | Enrolled, but the upload failed; not distributed yet |
| 6 rapid blinks | Capture failed or refused — authorize again in the portal |

Behavior and limits:

- Runs only guarded enrollment plus template upload; it never posts
  attendance scans, never installs distributed templates, and has no menu.
  It reports an authenticated sensor inventory snapshot every minute so the
  portal's automatic slot selection stays available, and posts display-only
  progress telemetry (`POST /api/device/enrollment/progress`) so the
  Teachers fingerprint dialog shows the live stage — authorized, finger
  prompts, storing, uploading, complete/failed — refreshed every 4 seconds
  while the dialog is open (migration `053`).
- Pairing and provisioning happen over USB serial: `SC-PAIR <adminPin>
  <pairingCode>` (115200 baud, newline ending), then the standard
  `scripts\provision-enrollment-key.ps1` (same `SC-KEY` protocol).
  Wait for `Paired as device ...`, then send `SC-KEY-INFO`. The numeric ID
  in `SC-KEY-INFO 1 <deviceId>` must match the selected portal device.
  Close Serial Monitor before running the provisioner on that COM port.
- Once the portal selects it as the enrollment scanner and an administrator
  authorizes an enrollment, the device picks the operation up within five
  seconds; the LED turns solid and Serial prints the capture prompts
  ("Place finger", "Remove finger", "Place the same finger again"). Three
  quick blinks confirm success; the template uploads automatically.
- A pending write journal resumes automatically and blocks new pairing, the
  same as the main firmware. Registration firmware 1.0.1 supports USB
  retirement after the old portal record is deleted. Upload that sketch
  with the original portal URL configured and flash erase disabled so the
  retirement tool can verify the saved ID and clear the sensor before removing
  the key. Registration firmware 1.0.0 does not implement the retirement commands.
- The classroom scanner firmware keeps its enrollment menu as a fallback;
  whichever device the portal selects as the enrollment scanner receives the
  operations.

## Deleting a distributed fingerprint ("Delete everywhere")

Fingerprint Management counts each enrolled finger once. Installing a copy
on another scanner does not consume another finger slot for the teacher.

To update an enrolled fingerprint, open **Teachers → Manage fingerprints** and
select **Rescan / replace** on that finger. With upload and distribution
enabled, confirm clearing the old fingerprint. Attendance matching for that
finger stops immediately. Once all scanners confirm clearance, choose
**Enroll replacement** to reopen enrollment with the same finger label
selected. Reserve a slot, record consent, and scan on the registration station.

With distribution, a template physically exists on many sensors, so the
legacy guarded single-scanner deletion cannot fully remove it. The
**Delete everywhere** action in **Teachers → Manage fingerprints** (shown
when `EnableTemplateDistribution` is on) performs a distributed deletion
(migration `054`):

1. The mapping row is deleted immediately — attendance matching stops
   everywhere at once (matching is server-side), and the encrypted blob,
   install records, and bindings are removed with it.
2. Every active, paired device that held the template (bindings, installs,
   and the upload source) is queued in `fingerprint_template_removals`.
3. The slot number stays **blocked**. Each device's distribution loop picks
   the removal up from `sync` (removals take priority over installs),
   deletes the sensor slot with a checked command, verifies the slot reads
   empty, and confirms through the authenticated `clear` action.
4. When the last device confirms, the slot block is released and the slot
   becomes available for new enrollments. Legacy mappings held by no device
   release their slot immediately.

Offline scanners delay the release until they reconnect and clear their
slot. Devices that were already retired or inactive are skipped; their
residual templates can never match because the mapping is gone. There is no
cancel: once requested, the deletion always completes.

## Limitations and roadmap

- Route gating is covered by `FingerprintTemplateSyncRouteTests`; no
  end-to-end hardware validation has occurred yet.
- Deleting a mapping removes its blob and install records, but residual
  templates on other sensors are only excluded from matching server-side;
  physical cleanup across all scanners is not yet implemented.
- Planned phases:
  - **Phase B (firmware, registration device)**: implemented in source
    `1.6.68` (opt-in) and enabled by default in `1.6.69`
    (`TEMPLATE_UPLOAD_ENABLED`); validated on hardware 2026-12-02.
  - **Phase C (firmware, classroom scanners)**: implemented in source `1.6.70`
    (`TEMPLATE_INSTALL_ENABLED`, on by default; requires enrollment writes):
    an idle paired scanner runs `sync` → `fetch` → checked `DownChar` +
    `Store` + occupancy check → `confirm` for up to three templates per
    cycle, every 60 seconds. The cycle is skipped while a write journal is
    pending, and backs off to 10 minutes while the server distribution flag
    is off and to 3 minutes after a failure. Not yet hardware-validated.
  - **Phase D (portal)**: distribution coverage and slot-capacity visibility.
