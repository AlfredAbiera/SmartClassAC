using SmartClassAC.Services;
using Xunit;

namespace SmartClassAC.Tests;

public sealed class ScheduleRecurrenceTests
{
    [Fact]
    public void CustomRecurrenceIncludesSaturdayAndSundayThroughSemesterEnd()
    {
        var start = new DateOnly(2026, 12, 4);
        var semesterEnd = new DateOnly(2026, 12, 13);
        var days = new[] { DayOfWeek.Sunday, DayOfWeek.Saturday };

        var dates = ScheduleRecurrence.ExpandDates(start, semesterEnd, ScheduleRecurrence.Custom, days);

        Assert.Equal(new[] { start.AddDays(1), start.AddDays(2), start.AddDays(8), semesterEnd }, dates);
        Assert.Equal("Sat, Sun", ScheduleRecurrence.Describe(ScheduleRecurrence.Custom, start, days));
    }
}
