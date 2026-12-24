#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>

#include "bundled_files.h"

namespace openvpn_dart
{
  namespace test
  {

    namespace
    {

      class BundledFiles : public ::testing::Test
      {
      protected:
        void SetUp() override
        {
          root_ = std::filesystem::path(::testing::TempDir()) /
                  (std::string("openvpn_dart_") +
                   ::testing::UnitTest::GetInstance()->current_test_info()->name());
          std::filesystem::remove_all(root_);
          source_ = root_ / "source";
          destination_ = root_ / "destination";
          std::filesystem::create_directories(source_);
          std::filesystem::create_directories(destination_);
          for (const char *name : kOpenVPNFiles)
          {
            Write(source_ / name);
          }
          Write(source_ / kTapInstaller);
        }

        void TearDown() override
        {
          std::error_code error;
          std::filesystem::remove_all(root_, error);
        }

        static void Write(const std::filesystem::path &path)
        {
          std::ofstream(path) << "content";
        }

        std::filesystem::path root_;
        std::filesystem::path source_;
        std::filesystem::path destination_;
      };

    } // namespace

    TEST_F(BundledFiles, AreAllCopied)
    {
      EXPECT_FALSE(HasOpenVPNFiles(destination_));
      CopyBundledFiles(source_, destination_);
      EXPECT_TRUE(HasOpenVPNFiles(destination_));
      EXPECT_TRUE(std::filesystem::exists(destination_ / kTapInstaller));
    }

    TEST_F(BundledFiles, AreTheOnlyOnesCopied)
    {
      Write(source_ / "app.exe");
      std::filesystem::create_directories(source_ / "data");
      Write(source_ / "data" / "app.so");
      CopyBundledFiles(source_, destination_);
      EXPECT_FALSE(std::filesystem::exists(destination_ / "app.exe"));
      EXPECT_FALSE(std::filesystem::exists(destination_ / "data"));
    }

    // openvpn.exe being there says nothing about the rest of an extraction
    // that failed part of the way.
    TEST_F(BundledFiles, AreNotAllThereWithAnyOneMissing)
    {
      for (const char *missing : kOpenVPNFiles)
      {
        CopyBundledFiles(source_, destination_);
        std::filesystem::remove(destination_ / missing);
        EXPECT_FALSE(HasOpenVPNFiles(destination_)) << missing;
      }
    }

    TEST_F(BundledFiles, AreCopiedPastOneThatCannotBe)
    {
      std::filesystem::remove(source_ / kOpenVPNFiles[0]);
      CopyBundledFiles(source_, destination_);
      EXPECT_FALSE(HasOpenVPNFiles(destination_));
      EXPECT_TRUE(std::filesystem::exists(destination_ / kOpenVPNFiles[1]));
      EXPECT_TRUE(std::filesystem::exists(destination_ / kTapInstaller));
    }

    // The installer has done its work once the driver is installed.
    TEST_F(BundledFiles, AreEnoughForOpenVPNWithoutTheInstaller)
    {
      CopyBundledFiles(source_, destination_);
      std::filesystem::remove(destination_ / kTapInstaller);
      EXPECT_TRUE(HasOpenVPNFiles(destination_));
    }

  } // namespace test
} // namespace openvpn_dart
