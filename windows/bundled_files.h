#ifndef FLUTTER_PLUGIN_OPENVPN_DART_BUNDLED_FILES_H_
#define FLUTTER_PLUGIN_OPENVPN_DART_BUNDLED_FILES_H_

#include <filesystem>
#include <system_error>

namespace openvpn_dart
{

    // Together the same files as openvpn_dart_bundled_libraries in
    // CMakeLists.txt. The installer is apart because OpenVPN runs without it
    // once the driver is there.
    constexpr const char *kOpenVPNFiles[] = {
        "openvpn.exe",
        "libcrypto-3-x64.dll",
        "libssl-3-x64.dll",
        "libpkcs11-helper-1.dll",
        "vcruntime140.dll",
    };
    constexpr const char *kTapInstaller = "tap-windows-installer.exe";

    // Whether |folder| has everything openvpn.exe needs to start.
    inline bool HasOpenVPNFiles(const std::filesystem::path &folder)
    {
        for (const char *name : kOpenVPNFiles)
        {
            std::error_code error;
            if (!std::filesystem::exists(folder / name, error))
            {
                return false;
            }
        }
        return true;
    }

    // Copies OpenVPN and the TAP installer. One that cannot be copied does not
    // keep the others from it, so look at what is there to know if it worked.
    inline void CopyBundledFiles(const std::filesystem::path &source,
                                 const std::filesystem::path &destination)
    {
        const auto copy = [&](const char *name)
        {
            std::error_code error;
            std::filesystem::copy_file(source / name, destination / name,
                                       std::filesystem::copy_options::overwrite_existing, error);
        };
        for (const char *name : kOpenVPNFiles)
        {
            copy(name);
        }
        copy(kTapInstaller);
    }

} // namespace openvpn_dart

#endif // FLUTTER_PLUGIN_OPENVPN_DART_BUNDLED_FILES_H_
