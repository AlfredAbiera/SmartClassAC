-- Links queued sensor removals back to the teacher whose fingerprint was
-- deleted, so the portal can show a persistent "Deleting" indicator on the
-- teacher directory row until every scanner confirms.
ALTER TABLE fingerprint_template_removals
    ADD COLUMN teacher_account_id BIGINT NULL;
