-- Encrypted template blobs captured by the enrollment scanner, plus per-device
-- install tracking so classroom scanners can pull and store each template.
CREATE TABLE IF NOT EXISTS fingerprint_template_blobs (
    fingerprint_template_id BIGINT NOT NULL PRIMARY KEY,
    blob_id VARCHAR(36) CHARACTER SET ascii COLLATE ascii_bin NOT NULL,
    protected_template VARBINARY(4125) NOT NULL,
    source_device_id VARCHAR(23) CHARACTER SET ascii COLLATE ascii_bin NOT NULL,
    created_utc DATETIME(6) NOT NULL DEFAULT CURRENT_TIMESTAMP(6),
    CONSTRAINT fk_fingerprint_blob_template
        FOREIGN KEY (fingerprint_template_id) REFERENCES fingerprint_templates(id) ON DELETE CASCADE
) ENGINE=InnoDB;

CREATE TABLE IF NOT EXISTS fingerprint_template_installs (
    fingerprint_template_id BIGINT NOT NULL,
    device_id VARCHAR(23) CHARACTER SET ascii COLLATE ascii_bin NOT NULL,
    installed_utc DATETIME(6) NOT NULL DEFAULT CURRENT_TIMESTAMP(6),
    PRIMARY KEY (fingerprint_template_id, device_id),
    CONSTRAINT fk_fingerprint_install_template
        FOREIGN KEY (fingerprint_template_id) REFERENCES fingerprint_templates(id) ON DELETE CASCADE
) ENGINE=InnoDB;

-- Distribution binds one template to many devices; widen the former
-- one-binding-per-template primary key. Existing single rows are preserved.
ALTER TABLE fingerprint_template_device_bindings
    DROP PRIMARY KEY,
    ADD PRIMARY KEY (fingerprint_template_id, device_id);
