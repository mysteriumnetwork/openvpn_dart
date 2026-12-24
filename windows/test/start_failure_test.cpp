#include <gtest/gtest.h>

#include <string>

#include "start_failure.h"

namespace openvpn_dart
{
  namespace test
  {

    // The outputs here are what the bundled OpenVPN 2.6.17 prints.

    TEST(FailureReason, FindsAnOptionsErrorAheadOfTheUsageHint)
    {
      EXPECT_EQ(FailureReason("Options error: In [CMD-LINE]:1: Error opening configuration file: client.ovpn\r\n"
                              "Use --help for more information.\r\n"),
                "Options error: In [CMD-LINE]:1: Error opening configuration file: client.ovpn");
    }

    TEST(FailureReason, DropsTheTimestampAndTheSignOff)
    {
      EXPECT_EQ(FailureReason("2026-12-24 10:56:21 OpenVPN 2.6.17 Windows\n"
                              "2026-12-24 10:56:21 All ovpn-dco adapters on this system are currently in use or disabled.\n"
                              "2026-12-24 10:56:21 Exiting due to fatal error\n"),
                "All ovpn-dco adapters on this system are currently in use or disabled.");
    }

    TEST(FailureReason, FindsWhyTheServerTurnedItAway)
    {
      EXPECT_EQ(FailureReason("2026-12-24 10:56:21 AUTH: Received control message: AUTH_FAILED\n"
                              "2026-12-24 10:56:21 SIGTERM[soft,auth-failure] received, process exiting\n"),
                "AUTH: Received control message: AUTH_FAILED");
    }

    TEST(FailureReason, IsEmptyWhenNothingWasSaid)
    {
      EXPECT_EQ(FailureReason(""), "");
      EXPECT_EQ(FailureReason("\r\n\r\n"), "");
      EXPECT_EQ(FailureReason("2026-12-24 10:56:21 \n"), "");
    }

    TEST(FailureReason, IsBounded)
    {
      EXPECT_EQ(FailureReason(std::string(5000, 'x')).size(), 300u);
    }

    TEST(MessageForDart, LeavesOutTheDataPathWhereverItIs)
    {
      const std::string path = "C:\\Users\\someone\\AppData\\Local\\OpenVPNDart";
      EXPECT_EQ(MessageForDart("not found at: " + path + "\\openvpn.exe, " + path, path),
                "not found at: \\openvpn.exe, ");
    }

    TEST(MessageForDart, KeepsTheMessageWhenThereIsNoDataPath)
    {
      EXPECT_EQ(MessageForDart("exit code 1", ""), "exit code 1");
    }

    // Windows words its errors in the system code page: here 1251, Russian.
    // The Dart side throws a FormatException on bytes that are not UTF-8.
    TEST(MessageForDart, ReplacesWhatIsNotAscii)
    {
      EXPECT_EQ(MessageForDart("error: \xCE\xF2\xEA\xE0\xE7", ""), "error: ?????");
    }

  } // namespace test
} // namespace openvpn_dart
