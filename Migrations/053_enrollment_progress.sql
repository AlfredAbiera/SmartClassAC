-- Latest enrollment progress stage reported by a scanner, for live display in
-- the portal fingerprint dialog. One row per device; display-only telemetry.
CREATE TABLE IF NOT EXISTS fingerprint_enrollment_progress (
    device_id BIGINT NOT NULL PRIMARY KEY,
    stage VARCHAR(32) CHARACTER SET ascii COLLATE ascii_bin NOT NULL,
    slot INT NOT NULL DEFAULT 0,
    updated_utc DATETIME(6) NOT NULL,
    CONSTRAINT fk_fingerprint_progress_device
        FOREIGN KEY (device_id) REFERENCES biometric_devices(id) ON DELETE CASCADE
) ENGINE=InnoDB;
