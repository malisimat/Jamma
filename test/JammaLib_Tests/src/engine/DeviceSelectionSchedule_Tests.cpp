#include "gtest/gtest.h"
#include "engine/DeviceSelectionSchedule.h"
using engine::DeviceSelectionSchedule;

TEST(DeviceSelectionScheduleTests, ExplicitApplyIsImmediatelyEligibleOnce)
{
	DeviceSelectionSchedule schedule;
	EXPECT_FALSE(schedule.Eligible());
	schedule.Submitted();
	ASSERT_TRUE(schedule.Eligible());
	schedule.Attempted(schedule.Revision);
	EXPECT_FALSE(schedule.Eligible());
	// A failed request must wait for the user to submit again.
	schedule.Submitted();
	EXPECT_TRUE(schedule.Eligible());
}

TEST(DeviceSelectionScheduleTests, LateCompletionPreservesASecondSubmission)
{
	DeviceSelectionSchedule schedule;
	schedule.Submitted();
	const auto admitted = schedule.Revision;
	schedule.Submitted();
	schedule.Attempted(admitted);
	EXPECT_TRUE(schedule.Eligible());
	schedule.Attempted(schedule.Revision);
	EXPECT_FALSE(schedule.Eligible());
}
