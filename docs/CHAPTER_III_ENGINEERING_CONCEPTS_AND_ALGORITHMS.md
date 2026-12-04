# Chapter III: Engineering Concepts and Algorithms

## 3.1 Introduction

SmartClass AC combines an ESP32 fingerprint-scanner device with a web portal
and MariaDB database. The device captures a fingerprint and reports the
sensor's matched template number; the portal validates the device, teacher,
classroom, and schedule before changing attendance records. The scanner then
displays the server's result. Optional outputs include a buzzer and an
infrared (IR) transmitter for relative air-conditioner commands.

This chapter describes the engineering concepts and algorithms present in the
repository source. The firmware source identifies itself as version `1.6.67`.
This description does not establish that this version has been built, uploaded,
or validated on physical hardware.

## 3.2 System architecture

The design separates local sensing and user interaction from centralized
business rules and persistence. The fingerprint sensor stores biometric
templates locally and performs the match. The portal stores the mapping from a
sensor slot to an eligible teacher and applies schedule and attendance rules.

```mermaid
flowchart LR
    Finger[Fingerprint] --> Sensor["Fingerprint sensor<br/>capture, feature processing and local match"]
    Sensor -->|Matched slot ID| ESP["ESP32 scanner<br/>state machine and keypad/LCD"]
    ESP -->|JSON scan request| API[ASP.NET Core device API]
    API --> Validate["Device, room, mapping,<br/>teacher and schedule validation"]
    Validate --> DB[(MariaDB)]
    DB --> Validate
    Validate -->|Action and display data| ESP
    ESP --> LCD[LCD result]
    ESP -->|Optional NEC IR| AC[Physical air conditioner]
    ESP --> Buzzer[Buzzer reminders]
    Admin[Administrator] --> Portal[Blazor portal]
    Teacher[Teacher] --> Sensor
    Portal --> API
```

The principal components and their engineering responsibilities are:

| Component | Input and processing | Output |
|---|---|---|
| Fingerprint sensor | Captures an image, converts it to a template representation, and searches its local template store. | Match result and sensor slot identifier, or a no-match/error result. |
| ESP32 firmware | Runs the scanning/menu state machine; reads sensor, keypad and network results; maintains local display and device state. | Scan/API requests, LCD notices, buzzer playback and optional IR transmission. |
| Device API and services | Authorizes the device, resolves the slot mapping, checks schedule and attendance conditions, and applies server-side state changes. | Structured result/action and persisted attendance or device state. |
| MariaDB | Stores accounts, schedules, attendance, device assignments, slot mappings and related workflow records. | Durable state used by server decisions. |
| Optional IR transmitter | Emits an encoded relative command after the server authorizes and claims an operation. | IR signal; it cannot confirm the air conditioner's reception or actual temperature. |

The project does not use a machine-learning classifier in the portal or
firmware. Fingerprint feature extraction and matching are performed by the
sensor module's own firmware; the ESP32 receives the resulting slot number.
The source does not expose or implement a custom biometric signal-processing
pipeline or a custom similarity threshold.

## 3.3 Embedded systems design

### 3.3.1 Hardware and peripheral interfaces

The scanner sketch initializes the peripherals and connections below:

| Subsystem | Interface in the sketch | Purpose |
|---|---|---|
| Fingerprint module | UART2, ESP32 RX GPIO 16 / TX GPIO 17, 57600 baud | Sensor commands, image capture and template search. |
| Keypad | 4 × 3 matrix; rows GPIO 14, 32, 33, 26; columns GPIO 27, 12, 25 | Opens menus and accepts local input. |
| LCD | I2C, address `0x27`, 16 × 2 display | Shows connection, scanning, menu and result states. |
| Wi-Fi | ESP32 Wi-Fi library | Connects to the portal and network time service. |
| DHT22 | GPIO 4 | Reads local temperature for display; not used as closed-loop AC feedback. |
| Buzzer | GPIO 13 | Plays the reminder/test melody. |
| IR emitter | GPIO 23 using `IRremoteESP8266` | Emits optional NEC-format AC commands. |
| AC relay | Disabled by default (`AC_RELAY_PIN = -1`) | No relay output is enabled by the default source setting. |

At startup, the sketch loads the persisted device identifier, initializes the
LCD and network, attempts time synchronization, checks portal health and
restores room status when possible, and verifies the fingerprint sensor UART
handshake. A failed fingerprint handshake leaves the unit stopped rather than
entering its normal scan loop.

### 3.3.2 Cooperative runtime and state machine

The firmware uses explicit display states to distinguish scanning, menus,
enrollment and temporary result screens. Menu and enrollment states take
ownership of the display and pause normal fingerprint scanning. Periodic
health, device-status and buzzer requests are scheduled through a background
task so routine polling does not usually block keypad handling. If task
creation fails, the sketch reports that condition and uses blocking polling
instead.

The main loop also detects Wi-Fi loss, marks the server offline and retries
connection periodically. After connectivity returns, it requests health and
room-status restoration. IR polling is performed from the normal scanning
state, not while a user is navigating a keypad menu.

```mermaid
stateDiagram-v2
    [*] --> Boot
    Boot --> NetworkSetup
    NetworkSetup --> SensorCheck
    SensorCheck --> Scanning: Sensor handshake succeeds
    SensorCheck --> SensorError: Handshake fails
    Scanning --> Scanning: No finger / result timeout
    Scanning --> ScanRequest: Finger matches locally
    ScanRequest --> Scanning: Server result displayed
    Scanning --> Menu: Keypad menu opened
    Menu --> Scanning: User exits
    Scanning --> Enrollment: Authorized enrollment flow
    Enrollment --> Scanning: Flow finishes
    Scanning --> Offline: Wi-Fi unavailable
    Offline --> Scanning: Wi-Fi restored and status refreshed
```

## 3.4 Fingerprint scanning and attendance algorithm

### 3.4.1 Local fingerprint search

The scanner performs the following sequence for one finger-down event:

1. If a previous event is still being handled, wait for the finger to be
   removed before accepting another scan.
2. Ask the sensor for an image. No finger returns to the loop; a poor image or
   communication problem displays a retry/error notice.
3. Convert the captured image into the sensor's template/search representation.
4. Confirm the sensor reports at least one stored template.
5. Search the sensor's local template store. If the fast-search command reports
   a packet communication error, the sketch tries the standard search command.
6. On a match, return the sensor slot ID. On a no-match or sensor error, show
   an appropriate local notice and do not send an attendance request.
7. Suppress further attempts until finger removal.

The sensor's matching score is diagnostic output; the sketch does not apply a
separate software confidence cutoff. A returned slot is only a local match and
is not, by itself, an attendance authorization.

### 3.4.2 Server-side validation and attendance decision

For a matched slot, the ESP32 sends the slot ID and paired device ID to
`/api/device/fingerprint/scan`. The server validates the device and then
resolves the slot to an active teacher. It excludes blocked slots and honors
scanner-specific template bindings when those bindings exist. It next checks
the room assignment, scan enablement, active attendance, and schedule window.
The database, not the fingerprint sensor, is authoritative for these rules.

The server-side decision can be summarized as:

```text
INPUT: sensorSlot, scannerId, schoolDate, schoolTime

if sensorSlot <= 0:
    reject as invalid
device = find active paired scanner(scannerId)
if device is missing:
    reject as unknown device
if device has no classroom:
    reject as unassigned
if attendance scanning is disabled:
    reject as disabled

teacher = find active teacher mapped to sensorSlot
          where slot is not blocked
          and mapping is global or bound to scannerId
if teacher is missing:
    reject as unknown fingerprint

if teacher has an active attendance:
    if active classroom differs from scanner classroom:
        reject as wrong room
    else:
        end attendance and return "ended"

schedule = find eligible in-window schedule(teacher, classroom, school time)
if schedule is missing:
    reject as no schedule

if attendance start succeeds:
    return "started"
else if an eligible in-window re-entry exists:
    reopen/update attendance and return its action
else:
    reject with the applicable schedule/attendance error
```

The schedule logic uses school-local date and time. The attendance start window
begins 15 minutes before the scheduled start and ends at the scheduled end.
The default late threshold is 15 minutes after the scheduled start; a start
after that threshold is recorded as `Late`, otherwise as `OnTime`. A teacher's
currently active class must be ended at its assigned classroom. A prior
classroom schedule can block the next class from starting until the handover
time, including an approved extension. Re-entry rules can reopen an eligible
attendance session without creating an unrelated physical fingerprint
identity.

For a schedule with start time \(t_s\), end time \(t_e\), and configured late
grace \(g\), the basic start window is
\(t_s - 15\text{ minutes} \leq t < t_e\). The outcome is `Late` when
\(t > t_s + g\), and `OnTime` otherwise, subject to the server's additional
eligibility, handover, substitution and existing-attendance checks.

The following diagram shows the input-validation and state-transition path:

```mermaid
flowchart TD
    A[Sensor returns slot ID] --> B[ESP32 sends slot and device ID]
    B --> C{Device active, paired and assigned?}
    C -->|No| R[Reject with device/room reason]
    C -->|Yes| D{Attendance scan enabled?}
    D -->|No| R
    D -->|Yes| E[Resolve active teacher mapping]
    E --> F{Mapping exists, slot unblocked,\nbinding permits this scanner?}
    F -->|No| R
    F -->|Yes| G{Teacher has active attendance?}
    G -->|Yes, same room| H[End attendance]
    G -->|Yes, other room| R
    G -->|No| I{Eligible schedule in time window?}
    I -->|No| R
    I -->|Yes| J{Attendance start succeeds?}
    J -->|Yes| K[Create attendance; return started]
    J -->|No| L{Eligible re-entry?}
    L -->|Yes| M[Update/reopen; return server action]
    L -->|No| R
    H --> N[Return action and display data]
    K --> N
    M --> N
    N --> O[ESP32 updates LCD and local room/relay state]
```

The scanner updates its local attendance/AC display state from the server
action. This display and any optional local relay output reflect the latest
successful software response; they do not prove that the physical AC changed.

## 3.5 Scheduling and attendance reconciliation

Attendance is processed on a scan and also reconciled periodically by a
server-side background service. The service uses the configured school time
zone and checks for schedule outcomes, including absent classes and open
attendance sessions that have passed their scheduled end plus the configured
missing-time-out grace period. A missing time-out is a system-derived outcome,
not a recorded physical punch. The service can also process eligible
missing-time-out notifications through the server-connected GSM modem.

The main attendance classifications are:

| Condition | System action |
|---|---|
| Eligible teacher starts within the configured late threshold | Record an `OnTime` attendance start. |
| Eligible teacher starts later than the late threshold but before the schedule ends | Record a `Late` attendance start. |
| Scheduled class ends without an attendance start | Reconcile an `Absent` outcome. |
| Active attendance remains open beyond scheduled end plus missing-time-out grace | Close as `MissingTimeOut`, subject to overlap rules. |
| Active attendance is explicitly scanned at its assigned room | Record the time-out and complete attendance. |

The server's room/AC status is a desired or recorded state. It is not a
measurement of room temperature or independent confirmation of the physical
air conditioner's power state.

## 3.6 Authenticated device communication and OTP

The scanner communicates with the portal using JSON HTTP requests and the
device API authorization mechanism. The scan endpoint requires a valid device
API key. Sensitive workflows use additional per-device credentials,
challenge-bound messages and authenticated responses where implemented.
These controls provide authorization and message integrity for the relevant
protocols; they do not substitute for HTTPS encryption on an untrusted network.

Two OTP workflows provide human-assisted authorization:

* Faculty menu access requests a one-time code sent to the faculty member's
  verified mobile number. After successful verification, the portal creates a
  short-lived session associated with that scanner and teacher.
* Attendance OTP is a separate, administrator-approved alternative for a
  particular class and attendance action. The code is scanner/class/action
  bound, expires, and is single-use. The portal rechecks schedule and
  attendance eligibility when the code is redeemed.

In both cases, the server validates and records the operation; the scanner
accepts the structured response and presents the outcome. SMS modem acceptance
does not prove delivery to a handset.

## 3.7 Optional IR air-conditioner synchronization

### 3.7.1 Control concept and constraints

The IR feature implements a server-coordinated, one-step-at-a-time control
procedure. It is not a direct temperature feedback controller: the DHT22
measurement is not fed into the IR target algorithm, and the sketch cannot
observe whether the physical AC received a command. An administrator must
physically set the AC to the portal target and confirm reconciliation for a
new scanner boot before synchronization is ready.

After reconciliation, the server compares its desired target with the
scanner's assumed temperature. It claims a single one-degree step at a time.
The scanner emits one NEC 32-bit command (`0x08E7A857` for increase or
`0x08E7906F` for decrease) and reports completion. When the optional v2 power
feature is enabled, power changes use a separate toggle code
(`0x08E700FF`), not separate on/off codes. The portal feature gates and
matching firmware protocol must both allow the operation.

For assumed temperature \(T_n\) and desired temperature \(T_d\), each claimed
temperature command advances by one degree toward the target:
\[
T_{n+1} = T_n + \operatorname{sign}(T_d - T_n), \quad T_n \ne T_d.
\]
The portal constrains target values, and the scanner waits instead of sending
temperature steps while attendance power is assumed off.

### 3.7.2 Claim-send-complete algorithm

```text
every 2 seconds while paired, online, in SCANNING state, and not halted:
    if this boot has not been registered:
        register a fresh boot identifier with the server
        if registration fails:
            send no IR command
            stop this poll

    response = request authenticated IR state/claim
    verify response authentication, digest, format, boot and command data
    if response is invalid or uncertain:
        mark IR halted for this runtime
        require restart and physical reconciliation
    else if server requires reconciliation or has no work:
        send no IR command
    else if server grants one temperature step or power toggle:
        emit exactly the granted IR code
        report command completion
        if completion is not authenticated and confirmed:
            mark IR halted
```

The server tracks a state progression equivalent to `reconcile` → `ready` →
`inflight` → `ready`. It advances the assumed state only after a matching
completion report. A failure or uncertain result halts further command
processing to avoid blind replay. A successful command receipt proves that the
software workflow completed, not that the air conditioner received the signal
or reached the requested state. Manual remote use or missed signals can make
the stored assumption inaccurate.

```mermaid
stateDiagram-v2
    [*] --> Reconcile: New boot registered
    Reconcile --> Ready: Admin verifies physical state and confirms
    Ready --> Ready: No command is due
    Ready --> InFlight: Server atomically claims one step/toggle
    InFlight --> Ready: Scanner sends and reports completion
    Ready --> Halted: Claim/response is uncertain
    InFlight --> Halted: Completion is uncertain
    Halted --> Reconcile: Restart and physical reconciliation
```

## 3.8 Guarded fingerprint enrollment and deletion

Enrollment, replacement, and individual deletion use guarded multi-step
workflows rather than treating an administrator's selection as immediate
permission to write the sensor. Depending on the operation and deployment
flags, the workflow may check the sensor inventory, reserve and block a slot,
validate a short-lived authorization, obtain a one-use server claim, persist a
local uncertainty journal before changing the sensor, check the sensor
acknowledgment, and submit an authenticated completion.

If the sensor write or network completion is uncertain, the local journal and
server-side guard are retained and the slot remains blocked until a supported
recovery path resolves the operation. This fail-closed behavior avoids
assuming that a timed-out request means the sensor write did not happen.
Feature flags, server provisioning and firmware options must agree; the
presence of code or database records does not mean a workflow has been enabled
or validated on a real sensor.

## 3.9 Buzzer reminders and asynchronous polling

The portal calculates reminder eligibility from configured buzzer settings,
class schedules and active attendance. The scanner polls for reminders and
queued tests; a claimed reminder is played as a five-second melody on the
buzzer output. A reminder identifier is remembered during the same boot to
avoid ordinary repeated playback. A poll claim is not proof that the buzzer
was audible, and outages or timing delays can cause a reminder to be missed.

The background polling task handles routine health, device-status and buzzer
work separately from the interactive scan loop. The feature uses cooperative
queues and request/result state, while the firmware's display state controls
when the sensor and keypad workflows can run. This design reduces routine
network waits in the UI path but does not make every user-initiated network
operation non-blocking.

## 3.10 Engineering limitations

1. **Sensor matching is a module responsibility.** The application receives a
   template slot ID, not raw biometric data or a custom match score.
2. **The portal authorizes attendance.** A local sensor match is not sufficient
   without the server's device, mapping, room, teacher and schedule checks.
3. **IR is open-loop at the physical appliance.** The system has no confirmed
   AC-side acknowledgment or measured setpoint feedback; the displayed target
   and assumed temperature may diverge from reality.
4. **Network and hardware state can be uncertain.** Timeout or power loss
   during guarded writes or IR operations requires the documented recovery or
   reconciliation process, not blind retry.
5. **Source review is not deployment validation.** Correct wiring, compatible
   sensor/IR hardware, server configuration, feature flags, network security,
   firmware build and physical tests must be confirmed for the target system.

## 3.11 Source references

The descriptions above are based on the implementation in:

* [ESP32 scanner sketch](../esp32/smartclass/smartclass.ino) and its protocol
  headers in [esp32/smartclass](../esp32/smartclass).
* [Device scan API](../Program.cs) and
  [DeviceFingerprintService](../Services/DeviceFingerprintService.cs).
* [MariaDB user/account repository](../Services/MariaDbUserAccountRepository.cs)
  for fingerprint mapping, schedule eligibility and attendance persistence.
* [AC IR state store](../Services/AcIrStateStore.cs) and
  [AC IR firmware protocol](../esp32/smartclass/ac_ir_protocol.h).
* [Attendance reconciliation service](../Services/AttendanceReconciliationService.cs).
* [Firmware process flow](./FIRMWARE_PROCESS_FLOW.md),
  [portal process flow](./PORTAL_PROCESS_FLOW.md) and
  [data model](./DATA_MODEL.md) for complementary operational and schema
  details.
