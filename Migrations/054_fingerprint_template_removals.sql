-- Queued per-device removals for distributed fingerprint templates. The slot
-- stays blocked (fingerprint_slot_blocks) until every listed device confirms
-- its sensor slot is empty; only then is the slot released for reuse.
CREATE TABLE IF NOT EXISTS fingerprint_template_removals (
    template_identifier BIGINT NOT NULL,
    device_id VARCHAR(23) CHARACTER SET ascii COLLATE ascii_bin NOT NULL,
    requested_by BIGINT NOT NULL,
    created_utc DATETIME(6) NOT NULL DEFAULT CURRENT_TIMESTAMP(6),
    PRIMARY KEY (template_identifier, device_id),
    CONSTRAINT fk_fingerprint_removal_admin FOREIGN KEY (requested_by) REFERENCES user_accounts(id)
) ENGINE=InnoDB;
