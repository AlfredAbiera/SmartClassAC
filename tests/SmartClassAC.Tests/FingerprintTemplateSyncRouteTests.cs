using System.Net;
using System.Net.Http.Json;
using Microsoft.AspNetCore.Builder;
using Microsoft.AspNetCore.Hosting;
using Microsoft.AspNetCore.Hosting.Server;
using Microsoft.AspNetCore.Hosting.Server.Features;
using Microsoft.Extensions.DependencyInjection;
using Microsoft.Extensions.Logging;
using SmartClassAC.Services;
using Xunit;

namespace SmartClassAC.Tests;

public sealed class FingerprintTemplateSyncRouteTests
{
    [Theory]
    [InlineData("Development")]
    [InlineData("Production")]
    public async Task RoutesAreDisabledByDefaultAndEnforceTransportAndApiKey(string environment)
    {
        var builder = WebApplication.CreateSlimBuilder(new WebApplicationOptions { EnvironmentName = environment });
        builder.Logging.ClearProviders();
        builder.WebHost.UseUrls("http://127.0.0.1:0");
        builder.Services.AddOptions();
        await using var app = builder.Build();
        app.MapFingerprintTemplateSyncRoutes((context, _) => context.Request.Headers["X-Device-Api-Key"] == "test-key");
        await app.StartAsync();
        var address = Assert.Single(app.Services.GetRequiredService<IServer>().Features.Get<IServerAddressesFeature>()!.Addresses);
        using var client = new HttpClient { BaseAddress = new Uri(address) };
        var actions = new[] { "upload", "sync", "fetch", "confirm", "clear" };
        var message = new FingerprintTemplateSyncMessage(
            "1000000001", 1, 1, null, new string('0', 64), new string('0', 64), new string('0', 64));

        foreach (var action in actions)
        {
            using var disabledChallenge = await client.PostAsJsonAsync($"api/device/fingerprint/template/{action}/challenge",
                new EnrollmentRecoveryChallengeRequest("1000000001"));
            Assert.Equal(HttpStatusCode.ServiceUnavailable, disabledChallenge.StatusCode);
            Assert.True(disabledChallenge.Headers.CacheControl?.NoStore);
            using var disabled = await client.PostAsJsonAsync($"api/device/fingerprint/template/{action}", message);
            Assert.Equal(HttpStatusCode.ServiceUnavailable, disabled.StatusCode);
            Assert.True(disabled.Headers.CacheControl?.NoStore);
        }

        // The upload flag must not enable distribution routes, and vice versa.
        app.Configuration["EnrollmentSecurity:EnableTemplateUpload"] = "true";
        foreach (var action in new[] { "sync", "fetch", "confirm", "clear" })
        {
            using var stillDisabled = await client.PostAsJsonAsync($"api/device/fingerprint/template/{action}/challenge",
                new EnrollmentRecoveryChallengeRequest("1000000001"));
            Assert.Equal(HttpStatusCode.ServiceUnavailable, stillDisabled.StatusCode);
        }
        app.Configuration["EnrollmentSecurity:EnableTemplateDistribution"] = "true";

        foreach (var action in actions)
        {
            using var unauthorized = await client.PostAsJsonAsync($"api/device/fingerprint/template/{action}/challenge",
                new EnrollmentRecoveryChallengeRequest("1000000001"));
            Assert.Equal(environment == "Development" ? HttpStatusCode.Unauthorized : HttpStatusCode.UpgradeRequired,
                unauthorized.StatusCode);
            using var unauthorizedAction = await client.PostAsJsonAsync($"api/device/fingerprint/template/{action}", message);
            Assert.Equal(environment == "Development" ? HttpStatusCode.Unauthorized : HttpStatusCode.UpgradeRequired,
                unauthorizedAction.StatusCode);
        }

        client.DefaultRequestHeaders.Add("X-Device-Api-Key", "test-key");
        using var invalid = await client.PostAsJsonAsync("api/device/fingerprint/template/upload/challenge",
            new EnrollmentRecoveryChallengeRequest("bad"));
        Assert.Equal(environment == "Development" ? HttpStatusCode.BadRequest : HttpStatusCode.UpgradeRequired,
            invalid.StatusCode);
    }
}
