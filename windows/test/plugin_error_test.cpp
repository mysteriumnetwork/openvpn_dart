#include <gtest/gtest.h>

#include <exception>
#include <string>

#include "plugin_error.h"

namespace openvpn_dart
{
  namespace test
  {

    TEST(PluginError, KeepsItsMessageOnceTheStringItWasBuiltFromIsGone)
    {
      try
      {
        std::string message = "exit code 1, All ovpn-dco adapters on this system are currently in use or disabled.";
        throw PluginError(message);
      }
      catch (const std::exception &e)
      {
        EXPECT_STREQ(e.what(), "exit code 1, All ovpn-dco adapters on this system are currently in use or disabled.");
      }
    }

  } // namespace test
} // namespace openvpn_dart
