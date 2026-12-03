using Microsoft.AspNetCore.Mvc;
using MySqlConnector;

namespace SmartClassAC.Services;

internal sealed record EnrollmentProgressReport(string? DeviceId, string? Stage, ushort Slot);
internal sealed record EnrollmentProgressView(string Stage, ushort Slot, DateTime UpdatedUtc);

/// <summary>
/// Display-only enrollment progress telemetry: the enrollment scanner reports
/// its current stage so the portal fingerprint dialog can mirror it live.
/// This is never used for authorization decisions.
/// </summary>
internal static class EnrollmentProgress
{
    private static readonly string[] Stages =
    {
        "authorized", "place_finger", "remove_finger", "place_again", "storing",
        "uploading", "complete", "upload_failed", "capture_failed", "failed", "held"
    };

    internal static void MapEnrollmentProgressRoutes(this WebApplication app, Func<HttpContext, IConfiguration, bool> isAuthorizedDevice)
    {
        app.MapPost("/api/device/enrollment/progress", async (
            EnrollmentProgressReport request, HttpContext context, IConfiguration configuration, CancellationToken cancellationToken) =>
        {
            context.Response.Headers.CacheControl = "no-store";
            if (!configuration.GetValue<bool>("EnrollmentSecurity:EnableOperationApi"))
                return Results.StatusCode(StatusCodes.Status503ServiceUnavailable);
            if (!context.Request.IsHttps && !app.Environment.IsDevelopment())
                return Results.StatusCode(StatusCodes.Status426UpgradeRequired);
            if (!isAuthorizedDevice(context, configuration)) return Results.Unauthorized();
            if (!EnrollmentMessageAuthentication.IsValidDeviceId(request.DeviceId) ||
                request.Stage is null || !Stages.Contains(request.Stage))
                return Results.BadRequest();
            var recorded = await RecordAsync(configuration, request.DeviceId!, request.Stage, request.Slot, cancellationToken);
            return recorded ? Results.Ok() : Results.StatusCode(StatusCodes.Status403Forbidden);
        }).WithMetadata(new RequestSizeLimitAttribute(1024));
    }

    private static string ConnectionString(IConfiguration configuration) =>
        configuration.GetConnectionString("SmartClassMariaDb")
        ?? throw new InvalidOperationException("Set ConnectionStrings:SmartClassMariaDb before reporting enrollment progress.");

    internal static async Task<bool> RecordAsync(IConfiguration configuration, string deviceId, string stage, ushort slot,
        CancellationToken cancellationToken = default)
    {
        await using var connection = new MySqlConnection(ConnectionString(configuration));
        await connection.OpenAsync(cancellationToken);
        await using var command = connection.CreateCommand();
        command.CommandText = @"REPLACE INTO fingerprint_enrollment_progress (device_id, stage, slot, updated_utc)
            SELECT d.id, @stage, @slot, UTC_TIMESTAMP(6) FROM biometric_devices d
            WHERE d.device_id=@deviceId AND d.is_active=TRUE AND d.paired_at IS NOT NULL;";
        command.Parameters.Add("@stage", MySqlDbType.VarChar).Value = stage;
        command.Parameters.Add("@slot", MySqlDbType.UInt16).Value = slot;
        command.Parameters.Add("@deviceId", MySqlDbType.VarChar).Value = deviceId;
        return await command.ExecuteNonQueryAsync(cancellationToken) > 0;
    }

    /// <summary>Latest stage reported by the configured enrollment scanner, if any.</summary>
    internal static async Task<EnrollmentProgressView?> ReadEnrollmentScannerAsync(IConfiguration configuration,
        CancellationToken cancellationToken = default)
    {
        await using var connection = new MySqlConnection(ConnectionString(configuration));
        await connection.OpenAsync(cancellationToken);
        await using var command = connection.CreateCommand();
        command.CommandText = @"SELECT p.stage, p.slot, p.updated_utc
            FROM fingerprint_enrollment_progress p
            INNER JOIN fingerprint_enrollment_scanner s ON s.singleton_id=1 AND s.device_id=p.device_id;";
        await using var reader = await command.ExecuteReaderAsync(cancellationToken);
        if (!await reader.ReadAsync(cancellationToken)) return null;
        return new EnrollmentProgressView(
            reader.GetString(0),
            Convert.ToUInt16(reader.GetInt32(1)),
            DateTime.SpecifyKind(reader.GetDateTime(2), DateTimeKind.Utc));
    }
}
