using Microsoft.AspNetCore.Components.Authorization;
using Microsoft.AspNetCore.Components.Server.ProtectedBrowserStorage;
using Microsoft.Extensions.Options;
using System.ComponentModel.DataAnnotations;
using System.Security.Claims;
using System.Security.Cryptography;

namespace SmartClassAC.Services;

public sealed class AuthService : IAuthService
{
    private readonly IUserAccountRepository _accounts;
    private readonly PasswordHasher _passwordHasher;
    private readonly DefaultAdminOptions _defaultAdmin;
    private readonly LoginAttemptLimiter _loginAttemptLimiter;
    private readonly SchoolTimeOptions _schoolTime;
    private readonly IConfiguration? _configuration;
    private readonly IServiceProvider? _services;
    private AuthenticatedUser? _currentUser;
    private PasswordResetChallenge? _passwordResetChallenge;

    private sealed record PasswordResetChallenge(string Code, string Token, DateTimeOffset ExpiresUtc)
    {
        public int FailedAttempts { get; set; }
        public bool Verified { get; set; }
    }

    public AuthService(
        IUserAccountRepository accounts,
        PasswordHasher passwordHasher,
        IOptions<DefaultAdminOptions> defaultAdmin,
        LoginAttemptLimiter loginAttemptLimiter,
        IOptions<SchoolTimeOptions> schoolTime,
        IConfiguration? configuration = null,
        IServiceProvider? services = null)
    {
        _accounts = accounts;
        _passwordHasher = passwordHasher;
        _defaultAdmin = defaultAdmin.Value;
        _loginAttemptLimiter = loginAttemptLimiter;
        _schoolTime = schoolTime.Value;
        _configuration = configuration;
        _services = services;
    }

    public async Task<LoginResult> LoginAsync(string usernameOrEmail, string password)
    {
        var identifier = usernameOrEmail.Trim();
        if (_loginAttemptLimiter.IsBlocked(identifier))
        {
            return LoginResult.Failure("Too many unsuccessful attempts. Try again in a few minutes.");
        }

        var account = await _accounts.FindByIdentifierAsync(identifier);
        if (account is null || !PortalLoginPolicy.CanSignIn(account.Role) || !_passwordHasher.Verify(password, account.PasswordHash))
        {
            _loginAttemptLimiter.RecordFailure(identifier);
            return LoginResult.Failure("Invalid username or password.");
        }

        _loginAttemptLimiter.RecordSuccess(identifier);

        _currentUser = new AuthenticatedUser(
            account.Id,
            account.Username,
            account.DisplayName,
            account.Email,
            account.Role,
            account.IsDefaultAdmin);

        return LoginResult.Success(_currentUser);
    }

    public Task LogoutAsync()
    {
        _currentUser = null;
        return Task.CompletedTask;
    }

    public async Task<AuthenticatedUser?> RestoreUserAsync(long accountId, CancellationToken cancellationToken = default)
    {
        var account = await _accounts.FindByIdAsync(accountId, cancellationToken);
        if (account is null || account.Id != accountId)
        {
            _currentUser = null;
            return null;
        }

        _currentUser = new AuthenticatedUser(
            account.Id,
            account.Username,
            account.DisplayName,
            account.Email,
            account.Role,
            account.IsDefaultAdmin);
        return _currentUser;
    }

    public Task<AuthenticatedUser?> GetCurrentUserAsync() => Task.FromResult(_currentUser);
    public Task<bool> IsInitialAdminSetupRequiredAsync() => _accounts.IsInitialAdminSetupRequiredAsync();

    public async Task<OperationResult> RequestPasswordResetAsync(string phone)
    {
        if (!MobilePhones.IsValid(phone))
        {
            return OperationResult.Failure(MobilePhones.RequirementMessage);
        }

        const string rateLimitKey = "smartclass:password-recovery";
        if (_loginAttemptLimiter.IsBlocked(rateLimitKey))
        {
            return OperationResult.Failure("Too many recovery requests. Try again in a few minutes.");
        }
        _loginAttemptLimiter.RecordFailure(rateLimitKey);
        _passwordResetChallenge = null;

        var expiresUtc = DateTimeOffset.UtcNow.AddMinutes(5);
        var delivery = await _accounts.CreatePasswordResetAsync(MobilePhones.Normalize(phone), expiresUtc);
        if (delivery is null)
        {
            return OperationResult.Success();
        }

        if (_services is null)
        {
            return OperationResult.Success();
        }

        var code = RandomNumberGenerator.GetInt32(1_000_000).ToString("D6", System.Globalization.CultureInfo.InvariantCulture);
        var settings = await _services.GetRequiredService<GsmModemSettingsStore>().GetAsync();
        var result = await _services.GetRequiredService<GsmSmsTransport>()
            .SendOtpAsync(settings, delivery.Phone, code);
        if (result is GsmSmsResult.Accepted or GsmSmsResult.DeliveryUnknown)
            _passwordResetChallenge = new(code, delivery.RawToken, expiresUtc);
        else
            _services.GetService<ILogger<AuthService>>()?.LogWarning("Password recovery SMS submission returned {Result}.", result);

        return OperationResult.Success();
    }

    public OperationResult VerifyPasswordResetCode(string code)
    {
        if (_passwordResetChallenge is { Verified: false, FailedAttempts: < 5 } challenge &&
            challenge.ExpiresUtc > DateTimeOffset.UtcNow)
        {
            if (string.Equals(challenge.Code, code, StringComparison.Ordinal))
            {
                challenge.Verified = true;
                return OperationResult.Success();
            }
            challenge.FailedAttempts++;
        }
        return OperationResult.Failure("The code is invalid or expired. If needed, request a new code.");
    }

    public async Task<OperationResult> CompletePasswordResetAsync(string newPassword, string confirmPassword)
    {
        if (_passwordResetChallenge is not { Verified: true } challenge || challenge.ExpiresUtc <= DateTimeOffset.UtcNow)
            return OperationResult.Failure("Your verification expired. Request a new code.");

        var result = await ResetPasswordAsync(challenge.Token, newPassword, confirmPassword);
        if (result.Succeeded)
            _passwordResetChallenge = null;
        return result;
    }

    public Task<string?> GetAdminRecoveryPhoneAsync() =>
        _currentUser is { Role: UserRole.Admin, IsDefaultAdmin: true } admin
            ? _accounts.GetAdminRecoveryPhoneAsync(admin.Id)
            : Task.FromResult<string?>(null);

    public async Task<OperationResult> UpdateAdminRecoveryPhoneAsync(string phone, string currentPassword)
    {
        if (_currentUser is not { Role: UserRole.Admin, IsDefaultAdmin: true } admin)
            return OperationResult.Failure("Only the default administrator can change the recovery mobile number.");
        if (!MobilePhones.IsValid(phone))
            return OperationResult.Failure(MobilePhones.RequirementMessage);

        var rateLimitKey = $"smartclass:recovery-number:{admin.Id}";
        if (_loginAttemptLimiter.IsBlocked(rateLimitKey))
            return OperationResult.Failure("Too many unsuccessful attempts. Try again in a few minutes.");

        var account = await _accounts.FindByIdAsync(admin.Id);
        if (account is not { Role: UserRole.Admin, IsDefaultAdmin: true } ||
            !_passwordHasher.Verify(currentPassword, account.PasswordHash))
        {
            _loginAttemptLimiter.RecordFailure(rateLimitKey);
            return OperationResult.Failure("The current administrator password is incorrect.");
        }

        _loginAttemptLimiter.RecordSuccess(rateLimitKey);
        return await _accounts.UpdateAdminRecoveryPhoneAsync(admin.Id, MobilePhones.Normalize(phone), account.PasswordHash);
    }

    public async Task<OperationResult> ResetPasswordAsync(string token, string newPassword, string confirmPassword)
    {
        if (string.IsNullOrWhiteSpace(token))
        {
            return OperationResult.Failure("The reset link is invalid or incomplete.");
        }

        if (!string.Equals(newPassword, confirmPassword, StringComparison.Ordinal))
        {
            return OperationResult.Failure("The new password and confirmation do not match.");
        }

        if (!PasswordPolicy.MeetsRequirements(newPassword))
        {
            return OperationResult.Failure(PasswordPolicy.RequirementMessage);
        }

        return await _accounts.ResetPasswordAsync(token, _passwordHasher.Hash(newPassword))
            ? OperationResult.Success()
            : OperationResult.Failure("This recovery request is invalid, expired, or has already been used. Request a new code.");
    }

    public async Task<OperationResult> CompleteInitialAdminSetupAsync(string phone)
    {
        if (!MobilePhones.IsValid(phone))
        {
            return OperationResult.Failure(MobilePhones.RequirementMessage);
        }

        return await _accounts.SetInitialAdminPhoneAsync(MobilePhones.Normalize(phone))
            ? OperationResult.Success()
            : OperationResult.Failure("The administrator mobile number could not be saved. It may already be registered.");
    }

    public async Task<OperationResult> UpdateAdministratorPasswordAsync(string currentPassword, string newPassword)
    {
        if (_currentUser is not { Role: UserRole.Admin, IsDefaultAdmin: true } currentUser)
        {
            return OperationResult.Failure("Only the default administrator can change these credentials.");
        }

        if (!await IsCurrentPasswordValidAsync(currentUser.Id, currentPassword))
        {
            return OperationResult.Failure("The current administrator password is incorrect.");
        }

        if (!PasswordPolicy.MeetsRequirements(newPassword))
        {
            return OperationResult.Failure(PasswordPolicy.RequirementMessage);
        }

        return await _accounts.UpdateDefaultAdminPasswordAsync(currentUser.Id, _passwordHasher.Hash(newPassword));
    }

    public async Task<OperationResult> RequestMobileOtpAsync(long? teacherId, string phone)
    {
        var actor = _currentUser;
        if (actor is null || actor.Role != UserRole.Admin && (actor.Role != UserRole.Teacher || teacherId != actor.Id))
            return OperationResult.Failure("You are not authorized to request mobile verification.");
        if (!MobilePhones.IsValid(phone)) return OperationResult.Failure(MobilePhones.RequirementMessage);
        var purpose = actor.Role == UserRole.Teacher ? "self" : teacherId is null ? "create" : "admin";
        if (_services is null) throw new InvalidOperationException("Mobile verification service is unavailable.");
        return await _services.GetRequiredService<PortalMobileOtp>().IssueAsync(actor.Id, purpose, teacherId ?? 0, MobilePhones.Normalize(phone));
    }

    public async Task<OperationResult> RequestSubstitutionOtpAsync(long scheduleId, long substituteId)
    {
        var authorization = RequireAdmin();
        if (authorization is not null) return authorization;
        if (_services is null) throw new InvalidOperationException("Substitution service is unavailable.");
        return await _services.GetRequiredService<ScheduleSubstitutionService>().RequestAsync(_currentUser!.Id, scheduleId, substituteId);
    }

    public async Task<OperationResult> RequestAttendanceOtpAsync(long scheduleId, string action)
    {
        var authorization = RequireAdmin();
        if (authorization is not null) return authorization;
        if (_services is null) throw new InvalidOperationException("Attendance verification service is unavailable.");
        if (_configuration?.GetValue<bool>("AttendanceOtp:EnableDeviceApi") != true)
            return OperationResult.Failure("Attendance OTP is disabled. Configure the scanner API before requesting a code.");
        return await _services.GetRequiredService<AttendanceOtpService>().RequestAsync(_currentUser!.Id, scheduleId, action);
    }

    public async Task<OperationResult> ConfirmSubstitutionAsync(long scheduleId, long substituteId, string code)
    {
        var authorization = RequireAdmin();
        if (authorization is not null) return authorization;
        if (_services is null) throw new InvalidOperationException("Substitution service is unavailable.");
        return await _services.GetRequiredService<ScheduleSubstitutionService>().ConfirmAsync(_currentUser!.Id, scheduleId, substituteId, code);
    }

    public async Task<OperationResult> RemoveSubstitutionAsync(long scheduleId)
    {
        var authorization = RequireAdmin();
        if (authorization is not null) return authorization;
        if (_services is null) throw new InvalidOperationException("Substitution service is unavailable.");
        return await _services.GetRequiredService<ScheduleSubstitutionService>().RemoveAsync(_currentUser!.Id, scheduleId);
    }

    public async Task<OperationResult> CreateTeacherAsync(CreateTeacherRequest request)
    {
        var authorization = RequireAdmin();
        if (authorization is not null)
        {
            return authorization;
        }

        var validation = TeacherAccountValidation.ValidateCreate(request);
        if (!validation.Succeeded) return validation;

        var cleanRequest = request with
        {
            DisplayName = request.DisplayName.Trim(),
            Username = request.Username.Trim(),
            EmployeeNumber = string.Empty,
            Email = string.IsNullOrWhiteSpace(request.Email) ? null : request.Email.Trim(),
            Phone = MobilePhones.Normalize(request.Phone),
            DevicePin = string.IsNullOrWhiteSpace(request.DevicePin) ? null : DevicePinCodes.Normalize(request.DevicePin),
            VerificationActorId = _currentUser!.Id
        };

        var result = await _accounts.CreateTeacherAsync(cleanRequest, _passwordHasher.Hash(request.Password));
        return await SendRegistrationAcknowledgmentAsync(result, cleanRequest.Phone);
    }

    public async Task<OperationResult> CreateImportedTeacherAsync(string name, string phone)
    {
        var authorization = RequireAdmin();
        if (authorization is not null) return authorization;
        var request = new CreateTeacherRequest(name.Trim(), $"teacher-{Guid.NewGuid():N}", string.Empty,
            null, phone.Trim(), $"A{Guid.NewGuid():N}a1");
        var validation = TeacherAccountValidation.ValidateCreate(request);
        if (!validation.Succeeded) return validation;
        if (!GsmSmsTransport.IsAsciiMobile(request.Phone)) return OperationResult.Failure(MobilePhones.RequirementMessage);
        if (_accounts is not MariaDbUserAccountRepository repository)
            throw new InvalidOperationException("CSV teacher import requires the MariaDB repository.");
        return await repository.CreateImportedTeacherAsync(request, _passwordHasher.Hash(request.Password));
    }

    public async Task<CsvImportResult> ImportCsvAsync(string kind, string csv)
    {
        var authorization = RequireAdmin();
        if (authorization is not null) return CsvImportResult.Failure(authorization.Error ?? "Administrator access required.");
        if (_services is null) throw new InvalidOperationException("CSV import service is unavailable.");
        return await _services.GetRequiredService<CsvImportService>().ImportAsync(kind, csv);
    }

    public async Task<OperationResult> UpdateAdminTeacherAsync(UpdateAdminTeacherRequest request)
    {
        var authorization = RequireAdmin();
        if (authorization is not null)
        {
            return authorization;
        }

        var validation = TeacherAccountValidation.ValidateUpdate(request);
        if (!validation.Succeeded) return validation;

        string? passwordHash = null;
        if (!string.IsNullOrEmpty(request.NewPassword))
        {
            passwordHash = _passwordHasher.Hash(request.NewPassword);
        }

        var cleanRequest = request with
        {
            DisplayName = request.DisplayName.Trim(),
            Username = request.Username.Trim(),
            EmployeeNumber = request.EmployeeNumber.Trim(),
            Email = string.IsNullOrWhiteSpace(request.Email) ? null : request.Email.Trim(),
            Phone = MobilePhones.Normalize(request.Phone),
            DevicePin = string.IsNullOrWhiteSpace(request.DevicePin) ? null : DevicePinCodes.Normalize(request.DevicePin),
            VerificationActorId = _currentUser!.Id
        };

        var result = await _accounts.UpdateAdminTeacherAsync(cleanRequest, passwordHash);
        return await SendRegistrationAcknowledgmentAsync(result, cleanRequest.Phone);
    }

    private async Task<OperationResult> SendRegistrationAcknowledgmentAsync(OperationResult result, string phone)
    {
        if (!result.Succeeded || !result.SendRegistrationAcknowledgment) return result;
        if (_services is null)
            return result with { Warning = "Faculty saved, but the registration SMS service is unavailable." };
        var warning = await _services.GetRequiredService<PortalMobileOtp>()
            .SendRegistrationAcknowledgmentAsync(phone, result.EmployeeNumber);
        return result with { Warning = warning };
    }

    public Task<IReadOnlyList<TeacherDirectoryEntry>> GetTeachersAsync() => _accounts.GetTeachersAsync();

    public async Task<TeacherProfileEntry?> GetTeacherProfileForAdminAsync(long accountId)
    {
        var authorization = RequireAdmin();
        return authorization is not null
            ? null
            : await _accounts.GetTeacherProfileAsync(accountId);
    }

    public async Task<OperationResult> DeleteTeacherAsync(long accountId)
    {
        var authorization = RequireAdmin();
        return authorization is not null
            ? authorization
            : await _accounts.DeleteTeacherAsync(accountId);
    }

    public async Task<OperationResult> SetTeacherActiveAsync(long accountId, bool isActive)
    {
        var authorization = RequireAdmin();
        return authorization is not null
            ? authorization
            : await _accounts.SetTeacherActiveAsync(accountId, isActive);
    }

    public Task<IReadOnlyList<ClassroomEntry>> GetClassroomsAsync() => _accounts.GetClassroomsAsync();
    public Task<IReadOnlyList<ScheduleDirectoryEntry>> GetSchedulesAsync() => _accounts.GetSchedulesAsync();

    public async Task<OperationResult> CreateClassroomAsync(CreateClassroomRequest request)
    {
        var authorization = RequireAdmin();
        if (authorization is not null)
        {
            return authorization;
        }

        if (string.IsNullOrWhiteSpace(request.Name) || request.Name.Trim().Length > 100)
        {
            return OperationResult.Failure("Enter a classroom name of 100 characters or fewer.");
        }

        if (request.TargetTemperature is < 16 or > 30 || request.MinimumTemperature is < 16 or > 30)
        {
            return OperationResult.Failure("Target and minimum temperatures must be between 16°C and 30°C.");
        }

        return await _accounts.CreateClassroomAsync(request with { Name = request.Name.Trim() });
    }

    public async Task<OperationResult> UpdateClassroomAsync(UpdateClassroomRequest request)
    {
        var authorization = RequireAdmin();
        if (authorization is not null)
        {
            return authorization;
        }

        if (request.Id <= 0 || string.IsNullOrWhiteSpace(request.Name) || request.Name.Trim().Length > 100)
        {
            return OperationResult.Failure("Enter a valid classroom name.");
        }

        if (request.TargetTemperature is < 16 or > 30 || request.MinimumTemperature is < 16 or > 30)
        {
            return OperationResult.Failure("Enter target and minimum temperatures from 16°C to 30°C.");
        }

        return await _accounts.UpdateClassroomAsync(request with { Name = request.Name.Trim() });
    }

    public async Task<OperationResult> DeleteClassroomAsync(long classroomId)
    {
        var authorization = RequireAdmin();
        return authorization is not null
            ? authorization
            : await _accounts.DeleteClassroomAsync(classroomId);
    }

    public async Task<OperationResult> CreateScheduleAsync(CreateScheduleRequest request)
    {
        var result = await CreateSchedulesAsync(request with { RecurrencePattern = ScheduleRecurrence.None });
        return result.Succeeded
            ? OperationResult.Success()
            : OperationResult.Failure(result.Error ?? "Schedule could not be saved.");
    }

    public Task<CreateSchedulesResult> CreateSchedulesAsync(CreateScheduleRequest request)
        => CreateSchedulesCoreAsync(request, false);

    public Task<CreateSchedulesResult> CreateImportedSchedulesAsync(CreateScheduleRequest request)
        => CreateSchedulesCoreAsync(request, true);

    private async Task<CreateSchedulesResult> CreateSchedulesCoreAsync(CreateScheduleRequest request, bool autoEnroll)
    {
        var authorization = RequireAdmin();
        if (authorization is not null)
        {
            return CreateSchedulesResult.Failure(authorization.Error ?? "Only an administrator can perform this action.");
        }

        if (request.TeacherAccountId <= 0 || request.ClassroomId <= 0)
        {
            return CreateSchedulesResult.Failure("Select a teacher and a classroom from the database directory.");
        }

        if (request.SemesterId <= 0)
        {
            return CreateSchedulesResult.Failure("Select a semester for this schedule.");
        }

        if (!ScheduleKinds.IsValid(request.ScheduleKind))
        {
            return CreateSchedulesResult.Failure("Schedule kind must be Regular or Makeup.");
        }

        if ((request.ScheduleKind == ScheduleKinds.Makeup) != (request.ReplacesScheduleId is > 0))
        {
            return CreateSchedulesResult.Failure("Makeup schedules must select one original class occurrence to replace.");
        }

        if (string.IsNullOrWhiteSpace(request.SubjectName) || request.SubjectName.Trim().Length > 160)
        {
            return CreateSchedulesResult.Failure("Enter a class subject of 160 characters or fewer.");
        }

        if (request.EndTime <= request.StartTime)
        {
            return CreateSchedulesResult.Failure("The end time must be later than the start time.");
        }

        var pattern = string.IsNullOrWhiteSpace(request.RecurrencePattern)
            ? ScheduleRecurrence.None
            : request.RecurrencePattern.Trim();
        if (request.ScheduleKind == ScheduleKinds.Makeup && pattern != ScheduleRecurrence.None)
        {
            return CreateSchedulesResult.Failure("A makeup replacement is a single class occurrence and cannot repeat.");
        }

        var clean = request with
        {
            SubjectName = request.SubjectName.Trim(),
            ScheduleKind = request.ScheduleKind.Trim(),
            RecurrencePattern = pattern,
            CustomWeekdays = pattern == ScheduleRecurrence.Custom ? request.CustomWeekdays : null
        };
        if (!autoEnroll) return await _accounts.CreateSchedulesAsync(clean);
        if (_accounts is not MariaDbUserAccountRepository repository)
            throw new InvalidOperationException("CSV schedule import requires the MariaDB repository.");
        return await repository.CreateImportedSchedulesAsync(clean);
    }

    public async Task<OperationResult> MoveScheduleAsync(MoveScheduleRequest request)
    {
        var authorization = RequireAdmin();
        if (authorization is not null)
        {
            return authorization;
        }

        if (request.ScheduleId <= 0)
        {
            return OperationResult.Failure("Select a schedule to move.");
        }

        if (request.EndTime <= request.StartTime)
        {
            return OperationResult.Failure("The end time must be later than the start time.");
        }

        return await _accounts.MoveScheduleAsync(request);
    }

    public async Task<OperationResult> DeleteScheduleAsync(long scheduleId)
    {
        var authorization = RequireAdmin();
        return authorization is not null
            ? authorization
            : await _accounts.DeleteScheduleAsync(scheduleId);
    }

    public Task<IReadOnlyList<SemesterEntry>> GetSemestersAsync() => _accounts.GetSemestersAsync();

    public async Task<OperationResult> CreateSemesterAsync(CreateSemesterRequest request)
    {
        var authorization = RequireAdmin();
        return authorization is not null
            ? authorization
            : await _accounts.CreateSemesterAsync(request);
    }

    public async Task<OperationResult> UpdateSemesterAsync(UpdateSemesterRequest request)
    {
        var authorization = RequireAdmin();
        return authorization is not null
            ? authorization
            : await _accounts.UpdateSemesterAsync(request);
    }

    public async Task<OperationResult> SetSemesterActiveAsync(long semesterId, bool isActive)
    {
        var authorization = RequireAdmin();
        return authorization is not null
            ? authorization
            : await _accounts.SetSemesterActiveAsync(semesterId, isActive);
    }

    public async Task<OperationResult> DeleteSemesterAsync(long semesterId)
    {
        var authorization = RequireAdmin();
        return authorization ?? await _accounts.DeleteSemesterAsync(semesterId);
    }

    public Task<IReadOnlyList<TeacherSemesterEntry>> GetTeacherSemestersAsync(long? semesterId = null) =>
        _accounts.GetTeacherSemestersAsync(semesterId);

    public async Task<OperationResult> EnrollTeacherInSemesterAsync(long teacherAccountId, long semesterId)
    {
        var authorization = RequireAdmin();
        return authorization is not null
            ? authorization
            : await _accounts.EnrollTeacherInSemesterAsync(teacherAccountId, semesterId);
    }

    public async Task<OperationResult> UnenrollTeacherFromSemesterAsync(long teacherAccountId, long semesterId)
    {
        var authorization = RequireAdmin();
        return authorization is not null
            ? authorization
            : await _accounts.UnenrollTeacherFromSemesterAsync(teacherAccountId, semesterId);
    }

    public async Task<TeacherProfileEntry?> GetMyTeacherProfileAsync()
    {
        if (_currentUser?.Role != UserRole.Teacher)
        {
            return null;
        }

        var profile = await _accounts.GetTeacherProfileAsync(_currentUser.Id);
        return profile is { IsActive: true } ? profile : null;
    }

    public async Task<OperationResult> UpdateMyTeacherProfileAsync(UpdateTeacherProfileRequest request)
    {
        var teacher = RequireTeacher();
        if (teacher is null)
        {
            return OperationResult.Failure("Only a signed-in teacher can update this profile.");
        }

        if (string.IsNullOrWhiteSpace(request.DisplayName) || request.DisplayName.Trim().Length > 160)
        {
            return OperationResult.Failure("Enter a valid teacher name.");
        }

        if (!string.IsNullOrWhiteSpace(request.Email) && !new EmailAddressAttribute().IsValid(request.Email.Trim()))
        {
            return OperationResult.Failure("Enter a valid email address, or leave it blank.");
        }

        if (!MobilePhones.IsValid(request.Phone))
        {
            return OperationResult.Failure(MobilePhones.RequirementMessage);
        }

        if (!string.IsNullOrEmpty(request.NewPassword) && !PasswordPolicy.MeetsRequirements(request.NewPassword))
        {
            return OperationResult.Failure(PasswordPolicy.RequirementMessage);
        }

        if (string.IsNullOrWhiteSpace(request.DevicePin) || !DevicePinCodes.IsValid(request.DevicePin))
        {
            return OperationResult.Failure(DevicePinCodes.RequirementMessage);
        }

        var result = await _accounts.UpdateTeacherProfileAsync(
            teacher.Id,
            request with
            {
                DisplayName = request.DisplayName.Trim(),
                Email = string.IsNullOrWhiteSpace(request.Email) ? null : request.Email.Trim(),
                Phone = MobilePhones.Normalize(request.Phone),
                DevicePin = DevicePinCodes.Normalize(request.DevicePin)
            },
            string.IsNullOrEmpty(request.NewPassword) ? null : _passwordHasher.Hash(request.NewPassword));

        if (result.Succeeded)
        {
            _currentUser = teacher with { DisplayName = request.DisplayName.Trim(), Email = string.IsNullOrWhiteSpace(request.Email) ? null : request.Email.Trim() };
        }

        return result;
    }

    public Task<IReadOnlyList<ScheduleDirectoryEntry>> GetMyTeacherSchedulesAsync() =>
        _currentUser?.Role == UserRole.Teacher
            ? _accounts.GetTeacherSchedulesAsync(_currentUser.Id)
            : Task.FromResult<IReadOnlyList<ScheduleDirectoryEntry>>(Array.Empty<ScheduleDirectoryEntry>());

    public async Task<IReadOnlyList<AttendanceLogEntry>> GetAttendanceLogsAsync()
    {
        if (_currentUser is null)
        {
            return Array.Empty<AttendanceLogEntry>();
        }

        await ReconcileAttendanceAsync();
        return _currentUser.Role == UserRole.Teacher
            ? await _accounts.GetAttendanceLogsAsync(_currentUser.Id)
            : _currentUser.Role == UserRole.Admin
                ? await _accounts.GetAttendanceLogsAsync()
                : Array.Empty<AttendanceLogEntry>();
    }

    public async Task<OperationResult> StartMyClassAsync(long scheduleId)
    {
        var teacher = RequireTeacher();
        if (teacher is null)
        {
            return OperationResult.Failure("Only a signed-in teacher can start a class.");
        }

        await ReconcileAttendanceAsync();
        var schoolNow = SchoolClock.GetNow(_schoolTime);
        return await _accounts.StartClassAsync(
            teacher.Id,
            scheduleId,
            DateOnly.FromDateTime(schoolNow),
            TimeOnly.FromDateTime(schoolNow));
    }

    public async Task<OperationResult> EndMyClassAsync()
    {
        var teacher = RequireTeacher();
        if (teacher is null)
        {
            return OperationResult.Failure("Only a signed-in teacher can end a class.");
        }

        await ReconcileAttendanceAsync();
        return await _accounts.EndClassAsync(teacher.Id);
    }

    public Task<IReadOnlyList<TeacherRequestEntry>> GetTeacherRequestsAsync() =>
        _currentUser?.Role == UserRole.Teacher
            ? _accounts.GetTeacherRequestsAsync(_currentUser.Id)
            : _currentUser?.Role == UserRole.Admin
                ? _accounts.GetTeacherRequestsAsync()
                : Task.FromResult<IReadOnlyList<TeacherRequestEntry>>(Array.Empty<TeacherRequestEntry>());

    public async Task<OperationResult> SubmitTeacherRequestAsync(SubmitTeacherRequest request)
    {
        var teacher = RequireTeacher();
        if (teacher is null)
        {
            return OperationResult.Failure("Only a signed-in teacher can submit a request.");
        }

        if (request.RequestType is not ("Leave" or "EarlyOut" or "Overtime"))
        {
            return OperationResult.Failure("Choose a valid request type.");
        }

        var today = SchoolClock.Today(_schoolTime);
        if (request.RequestType == "Leave" && request.RequestDate < today)
        {
            return OperationResult.Failure("Leave requests cannot be submitted for a past date.");
        }

        if (request.RequestType is "EarlyOut" or "Overtime" && request.RequestDate != today)
        {
            return OperationResult.Failure("Early-out and overtime requests must be submitted for today.");
        }

        if (string.IsNullOrWhiteSpace(request.Reason) || request.Reason.Trim().Length > 1000)
        {
            return OperationResult.Failure("Enter a request reason of 1,000 characters or fewer.");
        }

        return await _accounts.SubmitTeacherRequestAsync(teacher.Id, request with { Reason = request.Reason.Trim() });
    }

    public async Task<OperationResult> ReviewTeacherRequestAsync(ReviewTeacherRequest request)
    {
        var admin = RequireAdmin();
        if (admin is not null)
        {
            return admin;
        }

        if (request.Status is not ("Approved" or "Rejected"))
        {
            return OperationResult.Failure("Select Approved or Rejected.");
        }

        return await _accounts.ReviewTeacherRequestAsync(_currentUser!.Id, request);
    }

    public Task<IReadOnlyList<SupportTicketEntry>> GetSupportTicketsAsync() =>
        _currentUser?.Role == UserRole.Teacher
            ? _accounts.GetSupportTicketsAsync(_currentUser.Id)
            : _currentUser?.Role == UserRole.Admin
                ? _accounts.GetSupportTicketsAsync()
                : Task.FromResult<IReadOnlyList<SupportTicketEntry>>(Array.Empty<SupportTicketEntry>());

    public async Task<OperationResult> SubmitSupportTicketAsync(SubmitSupportTicket request)
    {
        var teacher = RequireTeacher();
        if (teacher is null)
        {
            return OperationResult.Failure("Only a signed-in teacher can submit a ticket.");
        }

        if (string.IsNullOrWhiteSpace(request.Category) || string.IsNullOrWhiteSpace(request.Details) || request.Details.Trim().Length > 2000)
        {
            return OperationResult.Failure("Enter a category and ticket details of 2,000 characters or fewer.");
        }

        return await _accounts.SubmitSupportTicketAsync(teacher.Id, request with { Category = request.Category.Trim(), Details = request.Details.Trim() });
    }

    public async Task<OperationResult> ReviewSupportTicketAsync(ReviewSupportTicket request)
    {
        var admin = RequireAdmin();
        if (admin is not null)
        {
            return admin;
        }

        if (request.Status is not ("Resolved" or "Dismissed"))
        {
            return OperationResult.Failure("Select Resolved or Dismissed.");
        }

        return await _accounts.ReviewSupportTicketAsync(_currentUser!.Id, request);
    }

    public Task<IReadOnlyList<TemperatureLogEntry>> GetTemperatureLogsAsync(long? classroomId = null) =>
        _currentUser is null
            ? Task.FromResult<IReadOnlyList<TemperatureLogEntry>>(Array.Empty<TemperatureLogEntry>())
            : _accounts.GetTemperatureLogsAsync(classroomId);

    public async Task<OperationResult> SetTemperatureAsync(SetTemperatureRequest request)
    {
        if (_currentUser is null)
        {
            return OperationResult.Failure("Sign in before sending a temperature command.");
        }

        if (request.ClassroomId <= 0 || request.TargetTemperature is < 16 or > 30 ||
            request.EventType is not ("TargetSet" or "EmergencyOverride" or "HardShutdown" or "RemoteOn" or "RemoteOff"))
        {
            return OperationResult.Failure("Enter a valid classroom, temperature, and command type.");
        }

        return await _accounts.SetTemperatureAsync(_currentUser.Id, request);
    }

    public Task<IReadOnlyList<BiometricDeviceEntry>> GetBiometricDevicesAsync() => _accounts.GetBiometricDevicesAsync();

    public async Task<OperationResult> SetEnrollmentScannerAsync(long? deviceRowId)
    {
        var authorization = RequireAdmin();
        if (authorization is not null)
        {
            return authorization;
        }

        if (deviceRowId is <= 0)
        {
            return OperationResult.Failure("Select a valid enrollment scanner.");
        }

        return await _accounts.SetEnrollmentScannerAsync(deviceRowId);
    }

    public async Task<IReadOnlyList<long>> GetBlockedFingerprintSlotsAsync()
    {
        if (RequireAdmin() is not null)
        {
            throw new UnauthorizedAccessException("Only administrators can view blocked fingerprint slots.");
        }
        return await _accounts.GetBlockedFingerprintSlotsAsync();
    }

    public async Task<FingerprintSlotInspection> InspectFingerprintSlotAsync(long templateId)
    {
        if (RequireAdmin() is not null)
        {
            throw new UnauthorizedAccessException("Only administrators can inspect fingerprint slots.");
        }
        if (templateId <= 0 || templateId > ushort.MaxValue)
        {
            throw new ArgumentOutOfRangeException(nameof(templateId), "Enter a sensor slot between 1 and 65535.");
        }
        return await _accounts.InspectFingerprintSlotAsync(templateId);
    }

    public async Task<OperationResult> SetFingerprintSlotBlockedAsync(long templateId, bool blocked)
    {
        var authorization = RequireAdmin();
        if (authorization is not null)
        {
            return authorization;
        }
        if (templateId <= 0 || templateId > ushort.MaxValue)
        {
            return OperationResult.Failure("Enter a sensor slot between 1 and 65535.");
        }
        return await _accounts.SetFingerprintSlotBlockedAsync(templateId, blocked);
    }

    public async Task<OperationResult> PrepareFingerprintEnrollmentAsync(long teacherId, string fingerPosition, long templateId)
    {
        var authorization = RequireAdmin();
        if (authorization is not null) return authorization;
        if (teacherId <= 0 || !FingerprintSlots.IsValid(fingerPosition) || templateId <= 0 || templateId > ushort.MaxValue)
            return OperationResult.Failure("Select a teacher, a finger, and a sensor slot between 1 and 65535.");
        return await _accounts.PrepareFingerprintEnrollmentAsync(teacherId, fingerPosition, templateId);
    }

    public async Task<OperationResult> PrepareFingerprintEnrollmentAutomaticallyAsync(long teacherId, string fingerPosition)
    {
        var authorization = RequireAdmin();
        if (authorization is not null) return authorization;
        if (teacherId <= 0 || !FingerprintSlots.IsValid(fingerPosition))
            return OperationResult.Failure("Select a teacher and a valid finger.");
        return await _accounts.PrepareFingerprintEnrollmentAutomaticallyAsync(teacherId, fingerPosition);
    }

    public async Task<OperationResult> PrepareFingerprintReplacementAsync(long scannerId, long teacherId, string fingerPosition, long slot)
    {
        var authorization = RequireAdmin();
        if (authorization is not null) return authorization;
        if (!FingerprintReplacementAvailability.IsEnabled(_configuration))
            return OperationResult.Failure("Same-slot replacement is disabled.");
        if (scannerId <= 0 || teacherId <= 0 || !FingerprintSlots.IsValid(fingerPosition) || slot <= 0 || slot > ushort.MaxValue)
            return OperationResult.Failure("Select a valid scanner, teacher, finger, and slot.");
        return await _accounts.PrepareFingerprintReplacementAsync(scannerId, teacherId, fingerPosition, slot);
    }

    public async Task<OperationResult> AuthorizeFingerprintReplacementAsync(long scannerId, long teacherId, string fingerPosition, long slot, string id)
    {
        var authorization = RequireAdmin();
        if (authorization is not null) return authorization;
        if (!FingerprintReplacementAvailability.IsEnabled(_configuration))
            return OperationResult.Failure("Same-slot replacement is disabled.");
        if (scannerId <= 0 || teacherId <= 0 || !FingerprintSlots.IsValid(fingerPosition) || slot <= 0 || slot > ushort.MaxValue ||
            !Guid.TryParseExact(id, "D", out var preparation) || preparation == Guid.Empty)
            return OperationResult.Failure("Select a valid replacement preparation.");
        return await _accounts.AuthorizeFingerprintReplacementAsync(_currentUser!.Id, scannerId, teacherId, fingerPosition, slot, preparation.ToString("D"));
    }

    public async Task<IReadOnlyList<TeacherFingerprint>> GetTeacherFingerprintsAsync(long teacherId)
    {
        if (RequireAdmin() is not null)
            throw new UnauthorizedAccessException("Only administrators can view teacher fingerprints.");
        if (teacherId <= 0)
            throw new ArgumentOutOfRangeException(nameof(teacherId));
        return await _accounts.GetTeacherFingerprintsAsync(teacherId);
    }

    public async Task<OperationResult> RenameTeacherFingerprintAsync(long teacherId, long slot, string currentFinger, string newFinger)
    {
        var authorization = RequireAdmin();
        if (authorization is not null) return authorization;
        if (teacherId <= 0 || slot <= 0 || slot > ushort.MaxValue ||
            !FingerprintSlots.IsValid(currentFinger) || !FingerprintSlots.IsValid(newFinger))
            return OperationResult.Failure("Select a valid teacher, fingerprint and finger label.");
        return await _accounts.RenameTeacherFingerprintAsync(teacherId, slot, currentFinger, newFinger);
    }

    public async Task<OperationResult> RequestFingerprintDeletionAsync(long teacherId, long slot, string fingerPosition, string deviceId)
    {
        var authorization = RequireAdmin();
        if (authorization is not null) return authorization;
        if (_configuration is null) throw new InvalidOperationException("Fingerprint deletion configuration is unavailable.");
        return await new FingerprintDeletionService(_configuration).RequestAsync(_currentUser!.Id, teacherId, slot, fingerPosition, deviceId);
    }

    public async Task<OperationResult> RequestDistributedFingerprintDeletionAsync(long teacherId, long slot, string fingerPosition)
    {
        var authorization = RequireAdmin();
        if (authorization is not null) return authorization;
        if (_configuration is null) throw new InvalidOperationException("Fingerprint deletion configuration is unavailable.");
        return await new FingerprintTemplateSyncService(_configuration).RequestDistributedDeletionAsync(_currentUser!.Id, teacherId, slot, fingerPosition);
    }

    public async Task<OperationResult> CancelFingerprintDeletionAsync(long teacherId, long slot, string requestId)
    {
        var authorization = RequireAdmin();
        if (authorization is not null) return authorization;
        if (teacherId <= 0 || slot is <= 0 or > ushort.MaxValue || !Guid.TryParseExact(requestId, "D", out var id) || id == Guid.Empty)
            return OperationResult.Failure("Select a valid teacher and fingerprint slot.");
        if (_configuration is null) throw new InvalidOperationException("Fingerprint deletion configuration is unavailable.");
        return await new FingerprintDeletionService(_configuration).CancelAsync(teacherId, slot, id);
    }

    public async Task<IReadOnlyList<FingerprintEnrollmentPreparation>> GetFingerprintEnrollmentPreparationsAsync()
    {
        if (RequireAdmin() is not null)
            throw new UnauthorizedAccessException("Only administrators can view enrollment preparations.");
        return await _accounts.GetFingerprintEnrollmentPreparationsAsync();
    }

    public async Task<OperationResult> CancelFingerprintEnrollmentPreparationAsync(string id)
    {
        var authorization = RequireAdmin();
        if (authorization is not null) return authorization;
        if (!Guid.TryParseExact(id, "D", out _))
            return OperationResult.Failure("Select a valid preparation.");
        return await _accounts.CancelFingerprintEnrollmentPreparationAsync(id);
    }

    public async Task<OperationResult> AuthorizeFingerprintEnrollmentAsync(string id, bool allowOccupiedSlot)
    {
        var authorization = RequireAdmin();
        if (authorization is not null) return authorization;
        if (!Guid.TryParseExact(id, "D", out var preparation) || preparation == Guid.Empty)
            return OperationResult.Failure("Select a valid preparation.");
        if (allowOccupiedSlot)
            return OperationResult.Failure("Replacement of an occupied fingerprint slot is not available yet.");
        return await _accounts.AuthorizeFingerprintEnrollmentAsync(_currentUser!.Id, preparation.ToString("D"), allowOccupiedSlot);
    }

    public async Task<OperationResult> RevokeFingerprintEnrollmentAuthorizationAsync(string id)
    {
        var authorization = RequireAdmin();
        if (authorization is not null) return authorization;
        if (!Guid.TryParseExact(id, "D", out var preparation) || preparation == Guid.Empty)
            return OperationResult.Failure("Select a valid preparation.");
        return await _accounts.RevokeFingerprintEnrollmentAuthorizationAsync(preparation.ToString("D"));
    }

    public async Task<OperationResult> CreateBiometricDeviceAsync(CreateBiometricDeviceRequest request)
    {
        var authorization = RequireAdmin();
        if (authorization is not null)
        {
            return authorization;
        }

        if (request.ClassroomId is <= 0)
        {
            return OperationResult.Failure("Select an active classroom or leave the device unassigned.");
        }

        if (request.ClassroomId is not null && request.TargetTemperature is not (>= 16 and <= 30))
        {
            return OperationResult.Failure("Target temperature must be between 16°C and 30°C for an assigned device.");
        }

        if (request.StatusPollingIntervalSeconds is < BiometricDeviceSettingsPolicy.MinStatusPollingIntervalSeconds
            or > BiometricDeviceSettingsPolicy.MaxStatusPollingIntervalSeconds)
        {
            return OperationResult.Failure(
                $"Status polling interval must be between {BiometricDeviceSettingsPolicy.MinStatusPollingIntervalSeconds} and {BiometricDeviceSettingsPolicy.MaxStatusPollingIntervalSeconds} seconds.");
        }

        return await _accounts.CreateBiometricDeviceAsync(request);
    }

    public async Task<OperationResult> UpdateBiometricDeviceAsync(UpdateBiometricDeviceRequest request)
    {
        var authorization = RequireAdmin();
        if (authorization is not null)
        {
            return authorization;
        }

        if (request.Id <= 0 || request.ClassroomId is <= 0)
        {
            return OperationResult.Failure("Select an active classroom or leave the device unassigned.");
        }

        if (request.ClassroomId is not null && request.TargetTemperature is not (>= 16 and <= 30))
        {
            return OperationResult.Failure("Target temperature must be between 16°C and 30°C for an assigned device.");
        }

        if (request.StatusPollingIntervalSeconds is < BiometricDeviceSettingsPolicy.MinStatusPollingIntervalSeconds
            or > BiometricDeviceSettingsPolicy.MaxStatusPollingIntervalSeconds)
        {
            return OperationResult.Failure(
                $"Status polling interval must be between {BiometricDeviceSettingsPolicy.MinStatusPollingIntervalSeconds} and {BiometricDeviceSettingsPolicy.MaxStatusPollingIntervalSeconds} seconds.");
        }

        return await _accounts.UpdateBiometricDeviceAsync(request);
    }

    public async Task<OperationResult> DeleteBiometricDeviceAsync(long id)
    {
        var authorization = RequireAdmin();
        if (authorization is not null)
        {
            return authorization;
        }

        if (id <= 0)
        {
            return OperationResult.Failure("Select a valid device to delete.");
        }

        return await _accounts.DeleteBiometricDeviceAsync(id);
    }

    public async Task<OperationResult> SetMyAdminDevicePinAsync(string pin)
    {
        var authorization = RequireAdmin();
        if (authorization is not null)
        {
            return authorization;
        }

        var clean = pin?.Trim();
        if (!AdminDevicePinCodes.IsValid(clean))
        {
            return OperationResult.Failure(AdminDevicePinCodes.RequirementMessage);
        }

        return await _accounts.SetAdminDevicePinHashAsync(_currentUser!.Id, _passwordHasher.Hash(clean!));
    }

    public async Task<OperationResult> RegenerateDevicePairingCodeAsync(long deviceRowId)
    {
        var authorization = RequireAdmin();
        if (authorization is not null)
        {
            return authorization;
        }

        return deviceRowId <= 0
            ? OperationResult.Failure("Select a valid device.")
            : await _accounts.RegenerateDevicePairingCodeAsync(deviceRowId);
    }

    public async Task<bool> HasAdminDevicePinAsync()
    {
        if (RequireAdmin() is not null)
        {
            return false;
        }

        return (await _accounts.GetAdminDevicePinHashesAsync()).Count > 0;
    }

    public async Task<OperationResult> RequestClearAllFingerprintDevicesAsync()
    {
        var authorization = RequireAdmin();
        if (authorization is not null)
        {
            return authorization;
        }

        return await _accounts.RequestClearAllFingerprintDevicesAsync();
    }

    public Task<int> CountFingerprintTemplatesAsync() => _accounts.CountFingerprintTemplatesAsync();

    public async Task<OperationResult> ResetSystemToFirstAccessAsync()
    {
        if (_currentUser is not { Role: UserRole.Admin, IsDefaultAdmin: true })
        {
            return OperationResult.Failure("Only the default administrator can reset the system.");
        }

        if (string.IsNullOrWhiteSpace(_defaultAdmin.Username) || string.IsNullOrWhiteSpace(_defaultAdmin.Password))
        {
            return OperationResult.Failure("Configure DefaultAdmin credentials in User Secrets before resetting the system.");
        }

        var result = await _accounts.ResetSystemToFirstAccessAsync(_defaultAdmin, _passwordHasher.Hash(_defaultAdmin.Password));
        if (!result.Succeeded) return result;
        _currentUser = null;
        return OperationResult.Success();
    }

    private OperationResult? RequireAdmin() => _currentUser?.Role == UserRole.Admin
        ? null
        : OperationResult.Failure("Only an administrator can perform this action.");

    private AuthenticatedUser? RequireTeacher() => _currentUser?.Role == UserRole.Teacher ? _currentUser : null;

    private async Task ReconcileAttendanceAsync()
    {
        var schoolNow = SchoolClock.GetNow(_schoolTime);
        await _accounts.ReconcileAttendanceOutcomesAsync(
            DateOnly.FromDateTime(schoolNow),
            TimeOnly.FromDateTime(schoolNow));
    }

    private async Task<bool> IsCurrentPasswordValidAsync(long accountId, string password)
    {
        if (string.IsNullOrEmpty(password))
        {
            return false;
        }

        var account = await _accounts.FindByIdAsync(accountId);
        return account is not null && _passwordHasher.Verify(password, account.PasswordHash);
    }
}

internal static class PortalLoginPolicy
{
    internal static bool CanSignIn(UserRole role) => role == UserRole.Admin;
}

public sealed class CustomAuthStateProvider : AuthenticationStateProvider
{
    private const string AccountIdStorageKey = "smartclass.account-id";
    private readonly IAuthService _authService;
    private readonly ProtectedSessionStorage _sessionStorage;
    private readonly IHttpContextAccessor _httpContextAccessor;

    public CustomAuthStateProvider(IAuthService authService, ProtectedSessionStorage sessionStorage, IHttpContextAccessor httpContextAccessor)
    {
        _authService = authService;
        _sessionStorage = sessionStorage;
        _httpContextAccessor = httpContextAccessor;
    }

    public override async Task<AuthenticationState> GetAuthenticationStateAsync()
    {
        var currentUser = await _authService.GetCurrentUserAsync();
        if (currentUser is null)
        {
            var accountIdClaim = _httpContextAccessor.HttpContext?.User.FindFirstValue(ClaimTypes.NameIdentifier);
            if (long.TryParse(accountIdClaim, out var cookieAccountId))
            {
                currentUser = await _authService.RestoreUserAsync(cookieAccountId);
            }

            try
            {
                if (currentUser is null)
                {
                    var storedAccount = await _sessionStorage.GetAsync<long>(AccountIdStorageKey);
                    if (storedAccount.Success)
                    {
                        currentUser = await _authService.RestoreUserAsync(storedAccount.Value);
                        if (currentUser is null)
                        {
                            await _sessionStorage.DeleteAsync(AccountIdStorageKey);
                        }
                    }
                }
            }
            catch (InvalidOperationException)
            {
                // Browser storage is unavailable during prerendering.
            }
        }

        if (currentUser is null)
        {
            return new AuthenticationState(new ClaimsPrincipal(new ClaimsIdentity()));
        }

        var claims = new[]
        {
            new Claim(ClaimTypes.NameIdentifier, currentUser.Id.ToString()),
            new Claim(ClaimTypes.Name, currentUser.DisplayName),
            new Claim(ClaimTypes.Role, currentUser.Role.ToString())
        };
        return new AuthenticationState(new ClaimsPrincipal(new ClaimsIdentity(claims, "SmartClass")));
    }

    public async Task NotifyUserAuthenticationAsync(long accountId)
    {
        await _sessionStorage.SetAsync(AccountIdStorageKey, accountId);
        NotifyAuthenticationStateChanged(GetAuthenticationStateAsync());
    }

    public async Task NotifyUserLogoutAsync()
    {
        await _sessionStorage.DeleteAsync(AccountIdStorageKey);
        NotifyAuthenticationStateChanged(Task.FromResult(new AuthenticationState(new ClaimsPrincipal(new ClaimsIdentity()))));
    }
}
