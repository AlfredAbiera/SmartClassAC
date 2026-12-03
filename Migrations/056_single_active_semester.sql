-- Prefer an active semester covering today when upgrading existing data.
SET @keep_semester = (
    SELECT id FROM semesters WHERE is_active = TRUE
    ORDER BY (CURRENT_DATE BETWEEN start_date AND end_date) DESC, start_date DESC, id DESC
    LIMIT 1
);

UPDATE semesters SET is_active = FALSE WHERE is_active = TRUE AND id <> @keep_semester;

ALTER TABLE semesters
    ADD COLUMN IF NOT EXISTS active_slot TINYINT GENERATED ALWAYS AS (CASE WHEN is_active = TRUE THEN 1 ELSE NULL END) PERSISTENT,
    ADD UNIQUE INDEX IF NOT EXISTS uq_semesters_active_slot (active_slot);
