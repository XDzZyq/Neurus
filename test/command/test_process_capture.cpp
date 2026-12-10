#include "platform/PlatformProcess.hpp"
#include "plugin/neurus_plugin_config.hpp"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

TEST(ProcessCaptureTest, PreservesArgumentTokensWithoutShellExpansion)
{
	const std::vector<std::string> tokens{"", "two words", "quote\"slash\\", "line\nnext", "$(echo ignored)", "路径"};
	std::vector<std::string> args{"-I", "-c", "import sys,json; print(json.dumps(sys.argv[1:]))"};
	args.insert(args.end(), tokens.begin(), tokens.end());
	const auto result = neurus::RunCapturedProcess(NEURUS_PLUGIN_PYTHON_EXECUTABLE, args, std::chrono::seconds(10));
	ASSERT_EQ(result.exitCode, 0) << result.error;
	EXPECT_FALSE(result.timedOut);
	EXPECT_EQ(nlohmann::json::parse(result.output).get<std::vector<std::string>>(), tokens);
}

TEST(ProcessCaptureTest, DrainsBothStreamsWhileBoundingRetainedOutput)
{
	const auto result = neurus::RunCapturedProcess(NEURUS_PLUGIN_PYTHON_EXECUTABLE,
		{"-I", "-c", "import sys; sys.stdout.write('x'*300000); sys.stderr.write('y'*300000)"},
		std::chrono::seconds(10), 1024);
	ASSERT_EQ(result.exitCode, 0);
	EXPECT_FALSE(result.timedOut);
	EXPECT_EQ(result.output, std::string(1024, 'x'));
	EXPECT_EQ(result.error, std::string(1024, 'y'));
}

TEST(ProcessCaptureTest, TerminatesTimedOutChild)
{
	const auto start = std::chrono::steady_clock::now();
	const auto result = neurus::RunCapturedProcess(NEURUS_PLUGIN_PYTHON_EXECUTABLE,
		{"-I", "-c", "import time; time.sleep(60)"}, std::chrono::milliseconds(200));
	EXPECT_TRUE(result.timedOut);
	EXPECT_NE(result.exitCode, 0);
	EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(5));
}
