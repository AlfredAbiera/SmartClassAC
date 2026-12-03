using System.Security.Cryptography;
using System.Text;
using Microsoft.AspNetCore.Mvc;
using MySqlConnector;

namespace SmartClassAC.Services;

internal sealed record FingerprintTemplateSyncMessage(
    string? DeviceId, long TemplateId, ushort Slot, string? Template,
    string? Challenge, string? ClientNonce, string? Tag);

internal sealed record DistributedDeletionStatus(long Slot, bool SlotReleased, IReadOnlyList<string> PendingDevices);

internal static class FingerprintTemplateSyncRoutes
{
    internal static void MapFingerprintTemplateSyncRoutes(this WebApplication app, Func<HttpContext, IConfiguration, bool> isAuthorizedDevice)
    {
        foreach (var action in new[] { "upload", "sync", "fetch", "confirm", "clear" })
        {
            var purpose = $"template_{action}";
            var flag = action == "upload"
                ? "EnrollmentSecurity:EnableTemplateUpload"
                : "EnrollmentSecurity:EnableTemplateDistribution";
            var route = $"/api/device/fingerprint/template/{action}";
            app.MapPost(route + "/challenge", async (EnrollmentRecoveryChallengeRequest request, HttpContext context,
                IConfiguration configuration, CancellationToken cancellationToken) =>
            {
                context.Response.Headers.CacheControl = "no-store";
                if (!configuration.GetValue<bool>(flag))
                    return Results.StatusCode(StatusCodes.Status503ServiceUnavailable);
                if (!context.Request.IsHttps && !app.Environment.IsDevelopment())
                    return Results.StatusCode(StatusCodes.Status426UpgradeRequired);
                if (!isAuthorizedDevice(context, configuration)) return Results.Unauthorized();
                if (!EnrollmentMessageAuthentication.IsValidDeviceId(request.DeviceId)) return Results.BadRequest();
                var challenge = await new EnrollmentChallengeStore(configuration).IssueAsync(request.DeviceId!, purpose, cancellationToken);
                return challenge.Challenge is null
                    ? Results.StatusCode(StatusCodes.Status429TooManyRequests)
                    : Results.Json(new { challenge = Convert.ToHexString(challenge.Challenge).ToLowerInvariant() });
            }).WithMetadata(new RequestSizeLimitAttribute(2048));

            app.MapPost(route, async (FingerprintTemplateSyncMessage request, HttpContext context,
                IConfiguration configuration, CancellationToken cancellationToken) =>
            {
                context.Response.Headers.CacheControl = "no-store";
                if (!configuration.GetValue<bool>(flag))
                    return Results.StatusCode(StatusCodes.Status503ServiceUnavailable);
                if (!context.Request.IsHttps && !app.Environment.IsDevelopment())
                    return Results.StatusCode(StatusCodes.Status426UpgradeRequired);
                if (!isAuthorizedDevice(context, configuration)) return Results.Unauthorized();
                var result = await new FingerprintTemplateSyncService(configuration).ExecuteAsync(action, request, cancellationToken);
                return result is null ? Results.StatusCode(StatusCodes.Status403Forbidden) : Results.Json(result);
            }).WithMetadata(new RequestSizeLimitAttribute(action == "upload" ? 8192 : 2048));
        }
    }
}

/// <summary>
/// Moves sensor template blobs between the enrollment scanner and the server,
/// and distributes stored blobs to every other paired scanner. Blobs are
/// encrypted at rest with <see cref="FingerprintTemplateProtector"/>.
/// </summary>
internal sealed class FingerprintTemplateSyncService(IConfiguration configuration)
{
    // AS608-family templates are 512-1536 bytes; the authenticated body cap
    // (4096 ASCII bytes) limits the Base64 payload, so cap plaintext at 2048.
    private const int MinTemplateSize = 32;
    private const int MaxTemplateSize = 2048;

    private string ConnectionString => configuration.GetConnectionString("SmartClassMariaDb")
        ?? throw new InvalidOperationException("Set ConnectionStrings:SmartClassMariaDb before syncing fingerprint templates.");

    internal async Task<EnrollmentRecoveryResponse?> ExecuteAsync(string action, FingerprintTemplateSyncMessage message, CancellationToken cancellationToken = default)
    {
        if (action is not ("upload" or "sync" or "fetch" or "confirm" or "clear") ||
            !EnrollmentMessageAuthentication.IsValidDeviceId(message.DeviceId) ||
            !TryHex(message.Challenge, out var challenge) || !TryHex(message.ClientNonce, out _) ||
            !TryHex(message.Tag, out var tag))
            return null;
        byte[]? template = null;
        if (action == "upload" && (message.Slot == 0 || !TryTemplate(message.Template, out template)))
            return null;
        if (action is "fetch" or "confirm" && (message.TemplateId <= 0 || message.Slot == 0))
            return null;
        if (action == "clear" && message.Slot == 0)
            return null;
        var key = await LoadKeyAsync(message.DeviceId!, cancellationToken);
        if (key is null) return null;
        try
        {
            var purpose = $"template_{action}";
            var body = action switch
            {
                "upload" => FormattableString.Invariant($"{message.Slot}\n{message.Template}\n{message.ClientNonce}\nupload\n"),
                "sync" => $"{message.ClientNonce}\n",
                "fetch" => FormattableString.Invariant($"{message.TemplateId}\n{message.Slot}\n{message.ClientNonce}\nfetch\n"),
                "clear" => FormattableString.Invariant($"{message.Slot}\n{message.ClientNonce}\nremoved\n"),
                _ => FormattableString.Invariant($"{message.TemplateId}\n{message.Slot}\n{message.ClientNonce}\nconfirmed\n")
            };
            if (!EnrollmentMessageAuthentication.VerifyTag(key, false, message.DeviceId!, purpose, challenge, Encoding.ASCII.GetBytes(body), tag))
                return null;
            var reply = await ExecuteAuthenticatedAsync(action, message.DeviceId!, message.TemplateId, message.Slot,
                template, message.ClientNonce!, SHA256.HashData(challenge), cancellationToken);
            if (reply is null) return null;
            var signature = EnrollmentMessageAuthentication.ComputeTag(key, true, message.DeviceId!, purpose, challenge, Encoding.ASCII.GetBytes(reply));
            return new EnrollmentRecoveryResponse(reply, Convert.ToHexString(signature).ToLowerInvariant());
        }
        finally
        {
            CryptographicOperations.ZeroMemory(key);
            if (template is not null) CryptographicOperations.ZeroMemory(template);
        }
    }

    private async Task<string?> ExecuteAuthenticatedAsync(string action, string deviceId, long templateId, ushort slot,
        byte[]? template, string nonce, byte[] challengeHash, CancellationToken cancellationToken)
    {
        await using var connection = new MySqlConnection(ConnectionString);
        await connection.OpenAsync(cancellationToken);
        await using var transaction = await connection.BeginTransactionAsync(cancellationToken);
        await using var device = connection.CreateCommand();
        device.Transaction = transaction;
        device.CommandText = @"SELECT id FROM biometric_devices
            WHERE device_id=@device AND is_active=TRUE AND paired_at IS NOT NULL
              AND (@upload=TRUE OR pending_clear_fingerprints=FALSE)
            FOR UPDATE;";
        device.Parameters.Add("@device", MySqlDbType.VarChar).Value = deviceId;
        device.Parameters.Add("@upload", MySqlDbType.Bool).Value = action == "upload";
        var deviceRow = await device.ExecuteScalarAsync(cancellationToken);
        if (deviceRow is null ||
            !await EnrollmentChallengeStore.ConsumeAsync(connection, transaction, deviceId,
                $"template_{action}", challengeHash, cancellationToken)) return null;

        return action switch
        {
            "upload" => await UploadAsync(connection, transaction, deviceId, slot, template!, nonce, cancellationToken),
            "sync" => await SyncAsync(connection, transaction, deviceId, nonce, cancellationToken),
            "fetch" => await FetchAsync(connection, transaction, templateId, slot, nonce, cancellationToken),
            "clear" => await ClearAsync(connection, transaction, deviceId, Convert.ToInt64(deviceRow), slot, nonce, cancellationToken),
            _ => await ConfirmAsync(connection, transaction, deviceId, Convert.ToInt64(deviceRow), templateId, slot, nonce, cancellationToken)
        };
    }

    // Only the device that finalized an enrollment (and therefore holds the
    // template binding) may upload the blob for that slot.
    private async Task<string?> UploadAsync(MySqlConnection connection, MySqlTransaction transaction,
        string deviceId, ushort slot, byte[] template, string nonce, CancellationToken cancellationToken)
    {
        await using var find = connection.CreateCommand();
        find.Transaction = transaction;
        find.CommandText = @"SELECT f.id, f.user_account_id FROM fingerprint_templates f
            INNER JOIN fingerprint_template_device_bindings b ON b.fingerprint_template_id=f.id AND b.device_id=@deviceId
            INNER JOIN user_accounts t ON t.id=f.user_account_id AND t.role='Teacher'
            WHERE f.template_identifier=@slot
              AND NOT EXISTS (SELECT 1 FROM fingerprint_slot_blocks s WHERE s.template_identifier=@slot)
            FOR UPDATE;";
        find.Parameters.Add("@deviceId", MySqlDbType.VarChar).Value = deviceId;
        find.Parameters.Add("@slot", MySqlDbType.UInt16).Value = slot;
        long foundTemplate, teacher;
        await using (var reader = await find.ExecuteReaderAsync(cancellationToken))
        {
            if (!await reader.ReadAsync(cancellationToken)) return null;
            foundTemplate = reader.GetInt64(0);
            teacher = reader.GetInt64(1);
        }

        var blobId = Guid.NewGuid();
        byte[] protectedTemplate;
        using (var protector = new FingerprintTemplateProtector(LoadTemplateStorageKey()))
            protectedTemplate = protector.Protect(teacher, blobId, template);

        // Replacing the blob invalidates prior distribution: other scanners
        // must reinstall, so their install and binding rows are removed.
        await using var store = connection.CreateCommand();
        store.Transaction = transaction;
        store.CommandText = @"DELETE FROM fingerprint_template_installs WHERE fingerprint_template_id=@template;
            DELETE FROM fingerprint_template_device_bindings WHERE fingerprint_template_id=@template AND device_id<>@deviceId;
            REPLACE INTO fingerprint_template_blobs (fingerprint_template_id, blob_id, protected_template, source_device_id)
            VALUES (@template, @blob, @protected, @deviceId);";
        store.Parameters.Add("@template", MySqlDbType.Int64).Value = foundTemplate;
        store.Parameters.Add("@deviceId", MySqlDbType.VarChar).Value = deviceId;
        store.Parameters.Add("@blob", MySqlDbType.VarChar).Value = blobId.ToString("D");
        store.Parameters.Add("@protected", MySqlDbType.VarBinary).Value = protectedTemplate;
        await store.ExecuteNonQueryAsync(cancellationToken);
        await transaction.CommitAsync(cancellationToken);
        return FormattableString.Invariant($"{foundTemplate}\n{slot}\n{nonce}\nstored\n");
    }

    private static async Task<string?> SyncAsync(MySqlConnection connection, MySqlTransaction transaction,
        string deviceId, string nonce, CancellationToken cancellationToken)
    {
        // Pending removals take priority: the slot must be cleared everywhere
        // before it can be released and reused.
        await using var removal = connection.CreateCommand();
        removal.Transaction = transaction;
        removal.CommandText = @"SELECT r.template_identifier FROM fingerprint_template_removals r
            WHERE r.device_id=@deviceId ORDER BY r.template_identifier LIMIT 1;";
        removal.Parameters.Add("@deviceId", MySqlDbType.VarChar).Value = deviceId;
        var pendingRemoval = await removal.ExecuteScalarAsync(cancellationToken);
        if (pendingRemoval is not null)
        {
            await transaction.CommitAsync(cancellationToken);
            return FormattableString.Invariant($"{nonce}\n{Convert.ToInt64(pendingRemoval)}\nremove\n");
        }

        await using var pending = connection.CreateCommand();
        pending.Transaction = transaction;
        pending.CommandText = @"SELECT f.id, f.template_identifier FROM fingerprint_template_blobs tb
            INNER JOIN fingerprint_templates f ON f.id=tb.fingerprint_template_id
            INNER JOIN user_accounts t ON t.id=f.user_account_id AND t.role='Teacher' AND t.is_active=TRUE
            WHERE NOT EXISTS (SELECT 1 FROM fingerprint_template_installs i
                              WHERE i.fingerprint_template_id=f.id AND i.device_id=@deviceId)
              AND NOT EXISTS (SELECT 1 FROM fingerprint_template_device_bindings b
                              WHERE b.fingerprint_template_id=f.id AND b.device_id=@deviceId)
              AND NOT EXISTS (SELECT 1 FROM fingerprint_slot_blocks s WHERE s.template_identifier=f.template_identifier)
            ORDER BY f.id LIMIT 1;";
        pending.Parameters.Add("@deviceId", MySqlDbType.VarChar).Value = deviceId;
        long foundTemplate = 0, foundSlot = 0;
        await using (var reader = await pending.ExecuteReaderAsync(cancellationToken))
        {
            if (await reader.ReadAsync(cancellationToken))
            {
                foundTemplate = reader.GetInt64(0);
                foundSlot = reader.GetInt64(1);
            }
        }
        await transaction.CommitAsync(cancellationToken);
        return foundTemplate == 0
            ? $"{nonce}\nnone\n"
            : FormattableString.Invariant($"{nonce}\n{foundTemplate}\n{foundSlot}\npending\n");
    }

    private async Task<string?> FetchAsync(MySqlConnection connection, MySqlTransaction transaction,
        long templateId, ushort slot, string nonce, CancellationToken cancellationToken)
    {
        await using var find = connection.CreateCommand();
        find.Transaction = transaction;
        find.CommandText = @"SELECT tb.blob_id, tb.protected_template, f.user_account_id
            FROM fingerprint_template_blobs tb
            INNER JOIN fingerprint_templates f ON f.id=tb.fingerprint_template_id
            WHERE tb.fingerprint_template_id=@template AND f.template_identifier=@slot
              AND NOT EXISTS (SELECT 1 FROM fingerprint_slot_blocks s WHERE s.template_identifier=@slot);";
        find.Parameters.Add("@template", MySqlDbType.Int64).Value = templateId;
        find.Parameters.Add("@slot", MySqlDbType.UInt16).Value = slot;
        Guid blobId;
        byte[] protectedTemplate;
        long teacher;
        await using (var reader = await find.ExecuteReaderAsync(cancellationToken))
        {
            if (!await reader.ReadAsync(cancellationToken)) return null;
            if (!Guid.TryParseExact(reader.GetString(0), "D", out blobId)) return null;
            protectedTemplate = (byte[])reader.GetValue(1);
            teacher = reader.GetInt64(2);
        }
        await transaction.CommitAsync(cancellationToken);

        byte[] template;
        try
        {
            using var protector = new FingerprintTemplateProtector(LoadTemplateStorageKey());
            template = protector.Unprotect(teacher, blobId, protectedTemplate);
        }
        catch (CryptographicException)
        {
            return null;
        }
        var encoded = Convert.ToBase64String(template);
        CryptographicOperations.ZeroMemory(template);
        return FormattableString.Invariant($"{templateId}\n{slot}\n{encoded}\n{nonce}\ntemplate\n");
    }

    private static async Task<string?> ConfirmAsync(MySqlConnection connection, MySqlTransaction transaction,
        string deviceId, long deviceRowId, long templateId, ushort slot, string nonce, CancellationToken cancellationToken)
    {
        await using var find = connection.CreateCommand();
        find.Transaction = transaction;
        find.CommandText = @"SELECT 1 FROM fingerprint_template_blobs tb
            INNER JOIN fingerprint_templates f ON f.id=tb.fingerprint_template_id
            WHERE tb.fingerprint_template_id=@template AND f.template_identifier=@slot FOR UPDATE;";
        find.Parameters.Add("@template", MySqlDbType.Int64).Value = templateId;
        find.Parameters.Add("@slot", MySqlDbType.UInt16).Value = slot;
        if (await find.ExecuteScalarAsync(cancellationToken) is null) return null;

        // Idempotent: a retried confirmation after a lost response succeeds.
        await using var install = connection.CreateCommand();
        install.Transaction = transaction;
        install.CommandText = @"INSERT IGNORE INTO fingerprint_template_installs (fingerprint_template_id, device_id)
            VALUES (@template, @deviceId);
            INSERT IGNORE INTO fingerprint_template_device_bindings (fingerprint_template_id, device_id)
            VALUES (@template, @deviceId);";
        install.Parameters.Add("@template", MySqlDbType.Int64).Value = templateId;
        install.Parameters.Add("@deviceId", MySqlDbType.VarChar).Value = deviceId;
        await install.ExecuteNonQueryAsync(cancellationToken);
        // The sensor's occupancy changed; stale inventory snapshots must not
        // drive slot selection anymore.
        await FingerprintSensorInventory.InvalidateAsync(connection, transaction, deviceRowId, cancellationToken);
        await transaction.CommitAsync(cancellationToken);
        return FormattableString.Invariant($"{templateId}\n{slot}\n{nonce}\ninstalled\n");
    }

    // The device attests its sensor slot is empty. Removing the queue entry
    // releases the slot block once every listed device has confirmed and no
    // other record claims the slot.
    private static async Task<string?> ClearAsync(MySqlConnection connection, MySqlTransaction transaction,
        string deviceId, long deviceRowId, ushort slot, string nonce, CancellationToken cancellationToken)
    {
        await using var find = connection.CreateCommand();
        find.Transaction = transaction;
        find.CommandText = @"SELECT 1 FROM fingerprint_template_removals
            WHERE template_identifier=@slot AND device_id=@deviceId FOR UPDATE;";
        find.Parameters.Add("@slot", MySqlDbType.UInt16).Value = slot;
        find.Parameters.Add("@deviceId", MySqlDbType.VarChar).Value = deviceId;
        if (await find.ExecuteScalarAsync(cancellationToken) is null) return null;

        await using var complete = connection.CreateCommand();
        complete.Transaction = transaction;
        complete.CommandText = @"DELETE FROM fingerprint_template_removals
                WHERE template_identifier=@slot AND device_id=@deviceId;
            DELETE FROM fingerprint_slot_blocks
                WHERE template_identifier=@slot
                  AND NOT EXISTS (SELECT 1 FROM fingerprint_template_removals r WHERE r.template_identifier=@slot)
                  AND NOT EXISTS (SELECT 1 FROM fingerprint_templates f WHERE f.template_identifier=@slot)
                  AND NOT EXISTS (SELECT 1 FROM fingerprint_enrollment_preparations p WHERE p.template_identifier=@slot)
                  AND NOT EXISTS (SELECT 1 FROM fingerprint_deletion_requests d WHERE d.template_identifier=@slot);";
        complete.Parameters.Add("@slot", MySqlDbType.UInt16).Value = slot;
        complete.Parameters.Add("@deviceId", MySqlDbType.VarChar).Value = deviceId;
        await complete.ExecuteNonQueryAsync(cancellationToken);
        await FingerprintSensorInventory.InvalidateAsync(connection, transaction, deviceRowId, cancellationToken);
        await transaction.CommitAsync(cancellationToken);
        return FormattableString.Invariant($"{slot}\n{nonce}\ncleared\n");
    }

    /// <summary>
    /// Administrator action: deletes a fingerprint mapping everywhere. Matching
    /// stops immediately (the mapping row is removed), every device holding the
    /// template is queued to clear its sensor slot, and the slot number stays
    /// blocked until all of them confirm. Legacy mappings with no devices
    /// release their slot immediately.
    /// </summary>
    internal async Task<OperationResult> RequestDistributedDeletionAsync(long adminId, long teacherId, long slot,
        string fingerPosition, CancellationToken cancellationToken = default)
    {
        if (!configuration.GetValue<bool>("EnrollmentSecurity:EnableTemplateDistribution"))
            return OperationResult.Failure("Template distribution is disabled in the portal configuration.");
        if (adminId <= 0 || teacherId <= 0 || slot is <= 0 or > ushort.MaxValue || !FingerprintSlots.IsValid(fingerPosition))
            return OperationResult.Failure("Select a valid teacher and fingerprint slot.");

        await using var connection = new MySqlConnection(ConnectionString);
        await connection.OpenAsync(cancellationToken);
        await using var transaction = await connection.BeginTransactionAsync(cancellationToken);

        await using var find = connection.CreateCommand();
        find.Transaction = transaction;
        find.CommandText = @"SELECT f.id FROM fingerprint_templates f
            INNER JOIN user_accounts t ON t.id=f.user_account_id AND t.role='Teacher'
            INNER JOIN user_accounts a ON a.id=@admin AND a.role='Admin' AND a.is_active=TRUE
            WHERE f.user_account_id=@teacher AND f.template_identifier=@slot
              AND f.finger_position=@finger COLLATE utf8mb4_unicode_ci
              AND NOT EXISTS (SELECT 1 FROM fingerprint_enrollment_preparations p WHERE p.template_identifier=@slot)
              AND NOT EXISTS (SELECT 1 FROM fingerprint_deletion_requests r WHERE r.template_identifier=@slot)
            FOR UPDATE;";
        find.Parameters.Add("@admin", MySqlDbType.Int64).Value = adminId;
        find.Parameters.Add("@teacher", MySqlDbType.Int64).Value = teacherId;
        find.Parameters.Add("@slot", MySqlDbType.Int64).Value = slot;
        find.Parameters.Add("@finger", MySqlDbType.VarChar).Value = fingerPosition;
        var template = await find.ExecuteScalarAsync(cancellationToken);
        if (template is null)
            return OperationResult.Failure("The fingerprint was not found, or a preparation or guarded deletion is pending for its slot.");

        await using var block = connection.CreateCommand();
        block.Transaction = transaction;
        block.CommandText = "INSERT IGNORE INTO fingerprint_slot_blocks (template_identifier) VALUES (@slot);";
        block.Parameters.Add("@slot", MySqlDbType.Int64).Value = slot;
        await block.ExecuteNonQueryAsync(cancellationToken);

        await using var queue = connection.CreateCommand();
        queue.Transaction = transaction;
        queue.CommandText = @"INSERT IGNORE INTO fingerprint_template_removals (template_identifier, device_id, requested_by, teacher_account_id)
            SELECT DISTINCT @slot, holders.device_id, @admin, @teacher FROM (
                SELECT b.device_id FROM fingerprint_template_device_bindings b WHERE b.fingerprint_template_id=@template
                UNION SELECT i.device_id FROM fingerprint_template_installs i WHERE i.fingerprint_template_id=@template
                UNION SELECT tb.source_device_id FROM fingerprint_template_blobs tb WHERE tb.fingerprint_template_id=@template
            ) holders
            INNER JOIN biometric_devices d ON d.device_id=holders.device_id
                AND d.is_active=TRUE AND d.paired_at IS NOT NULL;";
        queue.Parameters.Add("@slot", MySqlDbType.Int64).Value = slot;
        queue.Parameters.Add("@admin", MySqlDbType.Int64).Value = adminId;
        queue.Parameters.Add("@teacher", MySqlDbType.Int64).Value = teacherId;
        queue.Parameters.Add("@template", MySqlDbType.Int64).Value = Convert.ToInt64(template);
        var queued = await queue.ExecuteNonQueryAsync(cancellationToken);

        await using var remove = connection.CreateCommand();
        remove.Transaction = transaction;
        remove.CommandText = @"DELETE FROM fingerprint_templates WHERE id=@template;
            DELETE FROM fingerprint_slot_blocks
                WHERE template_identifier=@slot
                  AND NOT EXISTS (SELECT 1 FROM fingerprint_template_removals r WHERE r.template_identifier=@slot);";
        remove.Parameters.Add("@template", MySqlDbType.Int64).Value = Convert.ToInt64(template);
        remove.Parameters.Add("@slot", MySqlDbType.Int64).Value = slot;
        await remove.ExecuteNonQueryAsync(cancellationToken);
        await transaction.CommitAsync(cancellationToken);
        return OperationResult.Success() with
        {
            Warning = queued == 0
                ? "Fingerprint deleted. No scanners held it; the slot is released."
                : FormattableString.Invariant($"Fingerprint deleted. {queued} scanner(s) will clear the slot in the background; it is released after all confirm.")
        };
    }

    /// <summary>Teachers who still have queued sensor removals, for the
    /// directory's persistent "Deleting" indicator.</summary>
    internal async Task<IReadOnlyCollection<long>> GetPendingRemovalTeacherIdsAsync(CancellationToken cancellationToken = default)
    {
        var teachers = new HashSet<long>();
        await using var connection = new MySqlConnection(ConnectionString);
        await connection.OpenAsync(cancellationToken);
        await using var command = connection.CreateCommand();
        command.CommandText = @"SELECT DISTINCT teacher_account_id FROM fingerprint_template_removals
            WHERE teacher_account_id IS NOT NULL;";
        await using var reader = await command.ExecuteReaderAsync(cancellationToken);
        while (await reader.ReadAsync(cancellationToken)) teachers.Add(reader.GetInt64(0));
        return teachers;
    }

    /// <summary>Read-only tracking of a distributed deletion: which devices still
    /// have to clear the slot, and whether the slot has been released.</summary>
    internal async Task<DistributedDeletionStatus> GetDistributedDeletionStatusAsync(long slot,
        CancellationToken cancellationToken = default)
    {
        var pendingDevices = new List<string>();
        if (slot is <= 0 or > ushort.MaxValue) return new DistributedDeletionStatus(slot, false, pendingDevices);
        await using var connection = new MySqlConnection(ConnectionString);
        await connection.OpenAsync(cancellationToken);
        await using (var pending = connection.CreateCommand())
        {
            pending.CommandText = @"SELECT COALESCE(d.display_name, r.device_id) FROM fingerprint_template_removals r
                LEFT JOIN biometric_devices d ON d.device_id=r.device_id
                WHERE r.template_identifier=@slot ORDER BY 1;";
            pending.Parameters.Add("@slot", MySqlDbType.Int64).Value = slot;
            await using var reader = await pending.ExecuteReaderAsync(cancellationToken);
            while (await reader.ReadAsync(cancellationToken)) pendingDevices.Add(reader.GetString(0));
        }
        var released = pendingDevices.Count == 0;
        if (released)
        {
            await using var block = connection.CreateCommand();
            block.CommandText = "SELECT 1 FROM fingerprint_slot_blocks WHERE template_identifier=@slot;";
            block.Parameters.Add("@slot", MySqlDbType.Int64).Value = slot;
            released = await block.ExecuteScalarAsync(cancellationToken) is null;
        }
        return new DistributedDeletionStatus(slot, released, pendingDevices);
    }

    private byte[] LoadTemplateStorageKey()
    {
        var configured = configuration["EnrollmentSecurity:TemplateStorageKey"];
        if (string.IsNullOrWhiteSpace(configured))
            throw new InvalidOperationException("Set EnrollmentSecurity:TemplateStorageKey before syncing fingerprint templates.");
        byte[] key;
        try { key = Convert.FromBase64String(configured); }
        catch (FormatException exception) { throw new InvalidOperationException("EnrollmentSecurity:TemplateStorageKey must be a Base64-encoded 32-byte key.", exception); }
        if (key.Length != 32)
        {
            CryptographicOperations.ZeroMemory(key);
            throw new InvalidOperationException("EnrollmentSecurity:TemplateStorageKey must decode to 32 bytes.");
        }
        return key;
    }

    private async Task<byte[]?> LoadKeyAsync(string deviceId, CancellationToken cancellationToken)
    {
        var configured = configuration["EnrollmentSecurity:MasterKey"];
        if (string.IsNullOrWhiteSpace(configured))
            throw new InvalidOperationException("Set EnrollmentSecurity:MasterKey before syncing fingerprint templates.");
        byte[] master;
        try { master = Convert.FromBase64String(configured); }
        catch (FormatException exception) { throw new InvalidOperationException("EnrollmentSecurity:MasterKey must be a Base64-encoded 32-byte key.", exception); }
        try
        {
            if (master.Length != EnrollmentMessageAuthentication.KeySize)
                throw new InvalidOperationException("EnrollmentSecurity:MasterKey must decode to 32 bytes.");
            return await new EnrollmentDeviceCredentialStore(configuration).LoadAsync(deviceId, master, cancellationToken);
        }
        finally { CryptographicOperations.ZeroMemory(master); }
    }

    private static bool TryTemplate(string? value, out byte[] template)
    {
        template = Array.Empty<byte>();
        if (value is null || value.Length is < 4 or > 2736 || value.Length % 4 != 0 ||
            !value.All(c => c is >= 'A' and <= 'Z' or >= 'a' and <= 'z' or >= '0' and <= '9' or '+' or '/' or '='))
            return false;
        var buffer = new byte[value.Length / 4 * 3];
        if (!Convert.TryFromBase64String(value, buffer, out var written) ||
            written is < MinTemplateSize or > MaxTemplateSize)
        {
            CryptographicOperations.ZeroMemory(buffer);
            return false;
        }
        template = buffer.AsSpan(0, written).ToArray();
        CryptographicOperations.ZeroMemory(buffer);
        return true;
    }

    private static bool TryHex(string? value, out byte[] bytes)
    {
        bytes = Array.Empty<byte>();
        if (value is not { Length: 64 } || !value.All(c => c is >= '0' and <= '9' or >= 'a' and <= 'f'))
            return false;
        bytes = Convert.FromHexString(value);
        return true;
    }
}
