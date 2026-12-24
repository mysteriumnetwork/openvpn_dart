#include "openvpn_dart_plugin.h"
#include "start_failure.h"

#include <flutter/method_channel.h>
#include <flutter/plugin_registrar_windows.h>
#include <flutter/standard_method_codec.h>

#include <windows.h>
#include <shlobj.h>
#include <tlhelp32.h>
#include <memory>
#include <sstream>
#include <fstream>
#include <iterator>
#include <filesystem>
#include <regex>

namespace openvpn_dart
{

  namespace
  {

    // How long an OpenVPN left by an earlier run is given to go once it has
    // been terminated. Until it is gone it still holds the adapter, and a
    // connect that got there first would fail to open it.
    constexpr DWORD kOrphanExitWaitMs = 5000;

    // The longest path Windows accepts, in characters.
    constexpr size_t kMaxPathChars = 32768;

    // How long OpenVPN is given to fail on its options or its adapter before
    // the start is taken to have worked.
    constexpr DWORD kStartCheckMs = 500;

    // What OpenVPN needs to run. The same files as
    // openvpn_dart_bundled_libraries in CMakeLists.txt.
    constexpr const char *kBundledFiles[] = {
        "openvpn.exe",
        "tap-windows-installer.exe",
        "libcrypto-3-x64.dll",
        "libssl-3-x64.dll",
        "libpkcs11-helper-1.dll",
        "vcruntime140.dll",
    };

    // What has been written to |pipe| so far. Does not wait for more.
    std::string ReadAvailable(HANDLE pipe)
    {
      std::string text;
      char buffer[4096];
      DWORD available = 0;
      DWORD read = 0;
      while (PeekNamedPipe(pipe, nullptr, 0, nullptr, &available, nullptr) && available > 0 &&
             ReadFile(pipe, buffer, sizeof(buffer), &read, nullptr) && read > 0)
      {
        text.append(buffer, read);
      }
      return text;
    }

    // Null if the job cannot be made to kill on close, since a job without
    // that limit is no use here.
    HANDLE CreateKillOnCloseJob()
    {
      // Unnamed and with default security, so not inheritable. OpenVPN is
      // started inheriting handles, and a copy of this one in the child would
      // keep the job open after the app had gone, with nothing left to close
      // it.
      HANDLE job = CreateJobObjectW(nullptr, nullptr);
      if (job == nullptr)
      {
        return nullptr;
      }

      JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {};
      limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
      if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits)))
      {
        CloseHandle(job);
        return nullptr;
      }
      return job;
    }

    // Whether |process| is running the executable at |path|.
    bool RunsExecutable(HANDLE process, const std::filesystem::path &path)
    {
      std::wstring image(kMaxPathChars, L'\0');
      DWORD length = static_cast<DWORD>(image.size());
      if (!QueryFullProcessImageNameW(process, 0, image.data(), &length))
      {
        return false;
      }
      image.resize(length);

      // By file identity rather than by spelling, which differs in case, in
      // short 8.3 names and in how the folder was reached.
      std::error_code error;
      return std::filesystem::equivalent(std::filesystem::path(image), path, error);
    }

    // Whether the process that started |child| is still running.
    //
    // A process id is reused once its process has gone, so finding one in use
    // settles nothing by itself: whoever has it now must also be older than
    // the child to be the process that started it.
    bool IsCreatorAlive(DWORD creator_pid, HANDLE child)
    {
      HANDLE creator = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, creator_pid);
      if (creator == nullptr)
      {
        // No such process is the one answer that means gone. Anything else --
        // access denied, say -- is a process that cannot be identified, and it
        // is taken for the creator: leaving a stray OpenVPN behind costs less
        // than ending a tunnel that is in use.
        return GetLastError() != ERROR_INVALID_PARAMETER;
      }

      bool alive = WaitForSingleObject(creator, 0) == WAIT_TIMEOUT;
      if (alive)
      {
        FILETIME creator_start = {};
        FILETIME child_start = {};
        FILETIME exit_time = {};
        FILETIME kernel_time = {};
        FILETIME user_time = {};
        if (GetProcessTimes(creator, &creator_start, &exit_time, &kernel_time, &user_time) &&
            GetProcessTimes(child, &child_start, &exit_time, &kernel_time, &user_time))
        {
          alive = CompareFileTime(&creator_start, &child_start) <= 0;
        }
      }
      CloseHandle(creator);
      return alive;
    }

    // Ends every OpenVPN of ours that outlived the app that started it.
    //
    // "Ours" is the copy this plugin extracted, told by its path. Being named
    // openvpn.exe is not enough: OpenVPN GUI and OpenVPN Connect run one by
    // that name too, and theirs is not ours to end.
    //
    // And it has to have outlived its creator. A second instance of the app,
    // or a second engine in this one, constructs this plugin as well, and must
    // not end the tunnel the first is using.
    void TerminateOrphanedOpenVPN(const std::string &executable_path)
    {
      const std::filesystem::path own_executable(executable_path);

      HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
      if (snapshot == INVALID_HANDLE_VALUE)
      {
        return;
      }

      PROCESSENTRY32W entry = {};
      entry.dwSize = sizeof(entry);
      for (BOOL more = Process32FirstW(snapshot, &entry); more; more = Process32NextW(snapshot, &entry))
      {
        // Only to avoid opening every process on the machine. The path below
        // is what decides.
        if (lstrcmpiW(entry.szExeFile, L"openvpn.exe") != 0)
        {
          continue;
        }

        HANDLE process = OpenProcess(
            PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE | SYNCHRONIZE,
            FALSE, entry.th32ProcessID);
        if (process == nullptr)
        {
          continue;
        }

        if (RunsExecutable(process, own_executable) &&
            !IsCreatorAlive(entry.th32ParentProcessID, process))
        {
          OutputDebugStringA(("Ending an OpenVPN process left by an earlier run, PID " +
                              std::to_string(entry.th32ProcessID))
                                 .c_str());
          TerminateProcess(process, 0);
          WaitForSingleObject(process, kOrphanExitWaitMs);
        }
        CloseHandle(process);
      }
      CloseHandle(snapshot);
    }

  } // namespace

  // Static method registration
  void OpenVpnDartPlugin::RegisterWithRegistrar(
      flutter::PluginRegistrarWindows *registrar)
  {
    auto method_channel =
        std::make_unique<flutter::MethodChannel<flutter::EncodableValue>>(
            registrar->messenger(), "id.mysteriumvpn.openvpn_flutter/vpncontrol",
            &flutter::StandardMethodCodec::GetInstance());

    auto plugin = std::make_unique<OpenVpnDartPlugin>(registrar);

    method_channel->SetMethodCallHandler(
        [plugin_pointer = plugin.get()](const auto &call, auto result)
        {
          plugin_pointer->HandleMethodCall(call, std::move(result));
        });

    auto event_channel =
        std::make_unique<flutter::EventChannel<flutter::EncodableValue>>(
            registrar->messenger(), "id.mysteriumvpn.openvpn_flutter/vpnstatus",
            &flutter::StandardMethodCodec::GetInstance());

    auto handler = std::make_unique<
        flutter::StreamHandlerFunctions<flutter::EncodableValue>>(
        [plugin_pointer = plugin.get()](
            const flutter::EncodableValue *arguments,
            std::unique_ptr<flutter::EventSink<flutter::EncodableValue>> &&events)
            -> std::unique_ptr<flutter::StreamHandlerError<flutter::EncodableValue>>
        {
          return plugin_pointer->OnListenInternal(arguments, std::move(events));
        },
        [plugin_pointer = plugin.get()](const flutter::EncodableValue *arguments)
            -> std::unique_ptr<flutter::StreamHandlerError<flutter::EncodableValue>>
        {
          return plugin_pointer->OnCancelInternal(arguments);
        });

    event_channel->SetStreamHandler(std::move(handler));

    registrar->AddPlugin(std::move(plugin));
  }

  OpenVpnDartPlugin::OpenVpnDartPlugin(flutter::PluginRegistrarWindows *registrar)
      : registrar_(registrar),
        job_(nullptr),
        process_handle_(nullptr),
        pipe_read_(nullptr),
        pipe_write_(nullptr),
        is_connected_(false),
        is_monitoring_(false),
        current_status_("disconnected")
  {
    ZeroMemory(&process_info_, sizeof(process_info_));

    // Get the bundled OpenVPN path
    bundled_path_ = GetPluginDataPath();
    openvpn_executable_path_ = bundled_path_ + "\\openvpn.exe";

    // Extract bundled OpenVPN on first run or if files are missing
    if (!HasBundledFiles())
    {
      ExtractBundledOpenVPN();
    }

    // A tunnel is never carried from one run of the app to the next. Whatever
    // OpenVPN of ours is still running was left by a run that ended without
    // stopping it, and is holding the machine in a tunnel that nothing shows
    // or controls. With the job below that takes a build from before there was
    // one, or a start that could not be put in it.
    TerminateOrphanedOpenVPN(openvpn_executable_path_);

    job_ = CreateKillOnCloseJob();
  }

  OpenVpnDartPlugin::~OpenVpnDartPlugin()
  {
    try
    {
      OutputDebugStringA("OpenVpnDartPlugin destructor called");

      // Signal threads to stop
      is_monitoring_ = false;
      is_connected_ = false;

      // Stop VPN safely
      try
      {
        StopVPN();
      }
      catch (const std::exception &e)
      {
        OutputDebugStringA(("Error in StopVPN during cleanup: " + std::string(e.what())).c_str());
      }

      // Wait for threads with timeout
      if (monitor_thread_.joinable())
      {
        OutputDebugStringA("Waiting for monitor thread...");
        monitor_thread_.join();
      }
      if (log_thread_.joinable())
      {
        OutputDebugStringA("Waiting for log thread...");
        log_thread_.join();
      }

      // Clean up pipes
      if (pipe_read_)
      {
        CloseHandle(pipe_read_);
        pipe_read_ = nullptr;
      }
      if (pipe_write_)
      {
        CloseHandle(pipe_write_);
        pipe_write_ = nullptr;
      }

      // Last, once OpenVPN has been stopped the ordinary way: closing the job
      // ends whatever is still in it.
      if (job_)
      {
        CloseHandle(job_);
        job_ = nullptr;
      }

      OutputDebugStringA("OpenVpnDartPlugin cleanup completed");
    }
    catch (...)
    {
      OutputDebugStringA("Critical error in OpenVpnDartPlugin destructor - suppressing exception");
      // Never throw from destructor
    }
  }

  std::string OpenVpnDartPlugin::GetPluginDataPath()
  {
    // In an MSIX app the usual path is one only the app can use: Windows keeps
    // what is written there in the package's own folder, and openvpn.exe and
    // the TAP installer, which run outside the package, find nothing at it. So
    // ask for where the files really are. DONT_VERIFY because that folder may
    // not exist before the first write.
    PWSTR path = nullptr;
    HRESULT hr = SHGetKnownFolderPath(
        FOLDERID_LocalAppData,
        KF_FLAG_RETURN_FILTER_REDIRECTION_TARGET | KF_FLAG_DONT_VERIFY,
        nullptr, &path);

    std::string base_path;
    if (SUCCEEDED(hr))
    {
      std::wstring ws(path);
      int size_needed = WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), (int)ws.length(), nullptr, 0, nullptr, nullptr);
      base_path.resize(size_needed);
      WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), (int)ws.length(), &base_path[0], size_needed, nullptr, nullptr);
      CoTaskMemFree(path);
    }
    else
    {
      // Fallback
      char appdata[MAX_PATH];
      size_t size;
      if (getenv_s(&size, appdata, MAX_PATH, "LOCALAPPDATA") == 0 && size > 0)
      {
        base_path = appdata;
      }
      else
      {
        base_path = "C:\\ProgramData";
      }
    }

    std::string plugin_path = base_path + "\\OpenVPNDart";
    std::filesystem::create_directories(plugin_path);
    return plugin_path;
  }

  std::string OpenVpnDartPlugin::GetBundledOpenVPNPath()
  {
    // Get the DLL path where bundled resources are located
    HMODULE hModule = nullptr;
    GetModuleHandleExA(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        (LPCSTR)&OpenVpnDartPlugin::RegisterWithRegistrar,
        &hModule);

    char path[MAX_PATH];
    GetModuleFileNameA(hModule, path, MAX_PATH);

    std::filesystem::path dll_path(path);
    std::string bundle_subdir = dll_path.parent_path().string() + "\\openvpn_bundle";
    std::string dll_dir = dll_path.parent_path().string();

    // Check if openvpn_bundle subdirectory exists, otherwise use DLL directory
    if (std::filesystem::exists(bundle_subdir))
    {
      return bundle_subdir;
    }
    return dll_dir;
  }

  bool OpenVpnDartPlugin::HasBundledFiles()
  {
    for (const char *name : kBundledFiles)
    {
      std::error_code error;
      if (!std::filesystem::exists(std::filesystem::path(bundled_path_) / name, error))
      {
        return false;
      }
    }
    return true;
  }

  bool OpenVpnDartPlugin::ExtractBundledOpenVPN()
  {
    try
    {
      std::string source = GetBundledOpenVPNPath();
      std::string dest = bundled_path_;

      OutputDebugStringA(("Extracting from: " + source).c_str());
      OutputDebugStringA(("Extracting to: " + dest).c_str());

      if (source.empty() || dest.empty())
      {
        OutputDebugStringA("Invalid source or destination path");
        return false;
      }

      if (!std::filesystem::exists(source))
      {
        OutputDebugStringA(("Source bundle not found: " + source).c_str());
        return false;
      }

      // Ensure destination directory exists
      try
      {
        std::filesystem::create_directories(dest);
      }
      catch (const std::filesystem::filesystem_error &e)
      {
        OutputDebugStringA(("Failed to create destination directory: " + std::string(e.what())).c_str());
        return false;
      }

      // Only what OpenVPN needs. Without an openvpn_bundle folder the source is
      // the app's own, and copying all of it took a hundred megabytes and
      // failed as a whole over any one file.
      bool copied_all = true;
      for (const char *name : kBundledFiles)
      {
        std::error_code error;
        std::filesystem::copy_file(std::filesystem::path(source) / name,
                                   std::filesystem::path(dest) / name,
                                   std::filesystem::copy_options::overwrite_existing, error);
        if (error)
        {
          copied_all = false;
          OutputDebugStringA(("Failed to copy " + std::string(name) + ". Error: " +
                              std::to_string(error.value()))
                                 .c_str());
        }
      }
      return copied_all;
    }
    catch (const std::exception &e)
    {
      OutputDebugStringA(("Exception in ExtractBundledOpenVPN: " + std::string(e.what())).c_str());
      return false;
    }
    catch (...)
    {
      OutputDebugStringA("Unknown exception in ExtractBundledOpenVPN");
      return false;
    }
  }

  bool OpenVpnDartPlugin::IsTAPDriverInstalled()
  {
    // On Windows 11, DCO may be preferred over TAP
    if (IsWindows11OrGreater() && SupportsDCO())
    {
      // DCO is built into Windows kernel, no separate driver needed
      OutputDebugStringA("Using DCO driver (built-in for Windows 11)");
      return true;
    }

    // Check if TAP adapter exists in network adapters
    HKEY hKey;
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE,
                      "SYSTEM\\CurrentControlSet\\Control\\Class\\{4D36E972-E325-11CE-BFC1-08002BE10318}",
                      0, KEY_READ, &hKey) == ERROR_SUCCESS)
    {

      DWORD index = 0;
      char subkey_name[256];
      DWORD subkey_name_size = sizeof(subkey_name);

      while (RegEnumKeyExA(hKey, index++, subkey_name, &subkey_name_size,
                           nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS)
      {
        HKEY subkey;
        if (RegOpenKeyExA(hKey, subkey_name, 0, KEY_READ, &subkey) == ERROR_SUCCESS)
        {
          char component_id[256] = {0};
          DWORD size = sizeof(component_id);

          if (RegQueryValueExA(subkey, "ComponentId", nullptr, nullptr,
                               (LPBYTE)component_id, &size) == ERROR_SUCCESS)
          {
            std::string comp(component_id);
            if (comp.find("tap0901") != std::string::npos ||
                comp.find("wintun") != std::string::npos)
            {
              RegCloseKey(subkey);
              RegCloseKey(hKey);
              return true;
            }
          }
          RegCloseKey(subkey);
        }
        subkey_name_size = sizeof(subkey_name);
      }
      RegCloseKey(hKey);
    }
    return false;
  }

  bool OpenVpnDartPlugin::InstallTAPDriver()
  {
    // Run the TAP driver installer
    // Note: App already runs with admin privileges (requireAdministrator manifest)
    std::string installer_path = bundled_path_ + "\\tap-windows-installer.exe";

    if (!std::filesystem::exists(installer_path))
    {
      OutputDebugStringA(("TAP installer not found at: " + installer_path).c_str());
      return false;
    }

    OutputDebugStringA("Attempting to install TAP-Windows driver...");

    // Use CreateProcess since we already have admin rights
    std::string command_line = "\"" + installer_path + "\" /S"; // Silent install

    STARTUPINFOA si = {0};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;

    PROCESS_INFORMATION pi = {0};

    if (!CreateProcessA(
            nullptr,
            const_cast<char *>(command_line.c_str()),
            nullptr,
            nullptr,
            FALSE,
            CREATE_NO_WINDOW,
            nullptr,
            nullptr,
            &si,
            &pi))
    {
      DWORD error = GetLastError();
      OutputDebugStringA(("Failed to launch TAP installer. Error: " + std::to_string(error)).c_str());
      return false;
    }

    OutputDebugStringA("Waiting for TAP driver installation to complete...");
    DWORD waitResult = WaitForSingleObject(pi.hProcess, 60000); // 60 second timeout

    if (waitResult == WAIT_TIMEOUT)
    {
      OutputDebugStringA("TAP driver installation timed out");
      TerminateProcess(pi.hProcess, 1);
      CloseHandle(pi.hProcess);
      CloseHandle(pi.hThread);
      return false;
    }

    // Check exit code
    DWORD exitCode = 0;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);

    if (exitCode != 0)
    {
      OutputDebugStringA(("TAP installer exited with code: " + std::to_string(exitCode)).c_str());
      if (exitCode == 1)
      {
        OutputDebugStringA("Installation failed - may be blocked by Windows 11 security (Memory Integrity)");
      }
      return false;
    }

    OutputDebugStringA("TAP driver installation completed successfully");

    // Give Windows a moment to register the driver
    Sleep(2000);

    bool installed = IsTAPDriverInstalled();
    if (installed)
    {
      OutputDebugStringA("TAP driver verified: Successfully installed and detected");
    }
    else
    {
      OutputDebugStringA("TAP driver installation completed but driver not detected in registry");
    }

    return installed;
  }

  bool OpenVpnDartPlugin::IsWindows11OrGreater()
  {
    typedef LONG(WINAPI * RtlGetVersionPtr)(PRTL_OSVERSIONINFOW);
    HMODULE hNtDll = GetModuleHandleW(L"ntdll.dll");
    if (hNtDll)
    {
      RtlGetVersionPtr RtlGetVersion = (RtlGetVersionPtr)GetProcAddress(hNtDll, "RtlGetVersion");
      if (RtlGetVersion)
      {
        RTL_OSVERSIONINFOW osInfo = {sizeof(osInfo)};
        if (RtlGetVersion(&osInfo) == 0)
        {
          // Windows 11 is version 10.0 build 22000+
          bool isWin11 = (osInfo.dwMajorVersion == 10 && osInfo.dwBuildNumber >= 22000) ||
                         osInfo.dwMajorVersion > 10;
          if (isWin11)
          {
            OutputDebugStringA(("Detected Windows 11 or greater (Build: " + std::to_string(osInfo.dwBuildNumber) + ")").c_str());
          }
          return isWin11;
        }
      }
    }
    return false;
  }

  bool OpenVpnDartPlugin::SupportsDCO()
  {
    // Check if openvpn.exe has DCO (Data Channel Offload) available
    // DCO is built into OpenVPN 2.6+ but may not be enabled
    // Use --version to check build flags and DCO version status
    std::string test_cmd = "\"" + openvpn_executable_path_ + "\" --version";

    SECURITY_ATTRIBUTES sa = {sizeof(sa), nullptr, TRUE};
    HANDLE read_pipe, write_pipe;

    if (!CreatePipe(&read_pipe, &write_pipe, &sa, 0))
    {
      return false;
    }

    STARTUPINFOA si = {0};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.hStdOutput = write_pipe;
    si.hStdError = write_pipe;
    si.wShowWindow = SW_HIDE;

    PROCESS_INFORMATION pi = {0};

    BOOL success = CreateProcessA(
        nullptr,
        const_cast<char *>(test_cmd.c_str()),
        nullptr,
        nullptr,
        TRUE,
        CREATE_NO_WINDOW,
        nullptr,
        nullptr,
        &si,
        &pi);

    CloseHandle(write_pipe);

    if (!success)
    {
      CloseHandle(read_pipe);
      return false;
    }

    // Read output
    char buffer[4096];
    DWORD bytes_read;
    std::string output;

    while (ReadFile(read_pipe, buffer, sizeof(buffer) - 1, &bytes_read, nullptr) && bytes_read > 0)
    {
      buffer[bytes_read] = '\0';
      output += buffer;
    }

    WaitForSingleObject(pi.hProcess, 5000);
    CloseHandle(read_pipe);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);

    // Check if DCO is compiled in (look for [DCO] in build line)
    bool dcoCompiled = output.find("[DCO]") != std::string::npos;

    // Check DCO version line - if it's not "N/A", DCO is actually available
    bool dcoAvailable = false;
    size_t dcoPos = output.find("DCO version:");
    if (dcoPos != std::string::npos)
    {
      std::string dcoLine = output.substr(dcoPos, 100);
      size_t endPos = dcoLine.find('\n');
      if (endPos != std::string::npos)
      {
        dcoLine = dcoLine.substr(0, endPos);
      }
      // DCO is available if version is NOT "N/A"
      dcoAvailable = (dcoLine.find("N/A") == std::string::npos);

      if (dcoCompiled && dcoAvailable)
      {
        OutputDebugStringA(("DCO is compiled and available: " + dcoLine).c_str());
        return true;
      }
      else if (dcoCompiled && !dcoAvailable)
      {
        OutputDebugStringA(("DCO compiled but not available (" + dcoLine + "). TAP driver will be used.").c_str());
      }
    }

    if (!dcoCompiled)
    {
      OutputDebugStringA("DCO not compiled into this OpenVPN build");
    }

    return false;
  }

  void OpenVpnDartPlugin::EnsureTAPDriver()
  {
    OutputDebugStringA("=== Checking TAP Driver ===");

    if (IsTAPDriverInstalled())
    {
      OutputDebugStringA("TAP driver is already installed");
      return;
    }

    std::string installer_path = bundled_path_ + "\\tap-windows-installer.exe";

    // Extract bundled files if TAP installer is missing
    if (!std::filesystem::exists(installer_path))
    {
      OutputDebugStringA("TAP installer not found, extracting from bundle...");
      if (!ExtractBundledOpenVPN())
      {
        throw std::runtime_error("Failed to extract TAP installer from bundle");
      }

      // Verify extraction succeeded
      if (!std::filesystem::exists(installer_path))
      {
        throw std::runtime_error("TAP installer not found even after extraction: " + installer_path);
      }
    }

    OutputDebugStringA("TAP driver not found. Starting installation...");

    if (!InstallTAPDriver())
    {
      std::string error_msg = "Failed to install TAP driver.";

      if (IsWindows11OrGreater())
      {
        error_msg += "\n\nWindows 11 detected. To install the driver:\n";
        error_msg += "1. Run this application as Administrator, OR\n";
        error_msg += "2. Temporarily disable Memory Integrity:\n";
        error_msg += "   Settings > Privacy & Security > Windows Security > ";
        error_msg += "   Device Security > Core isolation > Memory integrity (turn OFF)\n";
        error_msg += "   Then restart the app and try again.";
      }
      else
      {
        error_msg += " Please run the application as Administrator and try again.";
      }

      throw std::runtime_error(error_msg);
    }

    // Verify installation succeeded
    if (!IsTAPDriverInstalled())
    {
      throw std::runtime_error("TAP driver installation completed but driver not detected. Please restart your computer and try again.");
    }

    OutputDebugStringA("TAP driver installed successfully");
  }

  std::string OpenVpnDartPlugin::CheckSecurityFeatures()
  {
    std::string warnings;

    if (!IsWindows11OrGreater())
    {
      return warnings;
    }

    // Check if running as Administrator
    BOOL isAdmin = FALSE;
    SID_IDENTIFIER_AUTHORITY NtAuthority = SECURITY_NT_AUTHORITY;
    PSID AdministratorsGroup;

    if (AllocateAndInitializeSid(&NtAuthority, 2,
                                 SECURITY_BUILTIN_DOMAIN_RID,
                                 DOMAIN_ALIAS_RID_ADMINS,
                                 0, 0, 0, 0, 0, 0,
                                 &AdministratorsGroup))
    {
      CheckTokenMembership(NULL, AdministratorsGroup, &isAdmin);
      FreeSid(AdministratorsGroup);
    }

    if (!isAdmin)
    {
      warnings += "Not running as Administrator. ";
    }

    warnings += "Windows 11 detected. If connection fails, check Windows Security: ";
    warnings += "Settings > Privacy & Security > Windows Security > Device Security > Core isolation. ";
    warnings += "Try disabling 'Memory integrity' if issues persist.";

    return warnings;
  }

  std::string OpenVpnDartPlugin::GetTAPAdapterName()
  {
    // Get the name of the TAP adapter
    HKEY hKey;
    std::string adapter_name = "TAP-Windows Adapter V9";

    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE,
                      "SYSTEM\\CurrentControlSet\\Control\\Network\\{4D36E972-E325-11CE-BFC1-08002BE10318}",
                      0, KEY_READ, &hKey) == ERROR_SUCCESS)
    {
      // Enumerate network adapters to find TAP
      DWORD index = 0;
      char subkey_name[256];
      DWORD subkey_name_size = sizeof(subkey_name);

      while (RegEnumKeyExA(hKey, index++, subkey_name, &subkey_name_size,
                           nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS)
      {
        std::string connection_key = std::string(subkey_name) + "\\Connection";
        HKEY conn_key;

        if (RegOpenKeyExA(hKey, connection_key.c_str(), 0, KEY_READ, &conn_key) == ERROR_SUCCESS)
        {
          char name[256] = {0};
          DWORD size = sizeof(name);

          if (RegQueryValueExA(conn_key, "Name", nullptr, nullptr,
                               (LPBYTE)name, &size) == ERROR_SUCCESS)
          {
            adapter_name = name;
            RegCloseKey(conn_key);
            break;
          }
          RegCloseKey(conn_key);
        }
        subkey_name_size = sizeof(subkey_name);
      }
      RegCloseKey(hKey);
    }

    return adapter_name;
  }

  void OpenVpnDartPlugin::HandleMethodCall(
      const flutter::MethodCall<flutter::EncodableValue> &method_call,
      std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result)
  {

    const std::string &method = method_call.method_name();

    if (method == "ensureTapDriver")
    {
      try
      {
        EnsureTAPDriver();
        result->Success(flutter::EncodableValue(true));
      }
      catch (const std::exception &e)
      {
        result->Error("TAP_DRIVER_ERROR", e.what());
      }
    }
    else if (method == "initialize")
    {
      OutputDebugStringA("=== OpenVPN Initialization Starting ===");

      // Log Windows version
      if (IsWindows11OrGreater())
      {
        OutputDebugStringA("Detected: Windows 11 or greater");
        std::string secWarnings = CheckSecurityFeatures();
        if (!secWarnings.empty())
        {
          OutputDebugStringA(("Security warnings: " + secWarnings).c_str());
        }
      }
      else
      {
        OutputDebugStringA("Detected: Windows 10 or earlier");
      }

      // Log DCO support
      if (std::filesystem::exists(openvpn_executable_path_))
      {
        if (SupportsDCO())
        {
          OutputDebugStringA("DCO (Data Channel Offload) is available");
        }
        else
        {
          OutputDebugStringA("DCO not available, will use TAP driver");
        }
      }

      // Just check if TAP driver is installed, don't auto-install
      bool tap_installed = IsTAPDriverInstalled();

      if (!tap_installed)
      {
        std::string user_message = "TAP-Windows network driver is required but not installed.\n\n";
        user_message += "Please call 'ensureTapDriver()' method to install the driver.\n\n";

        if (IsWindows11OrGreater())
        {
          user_message += "Windows 11 Note: You may need to run as Administrator.\n";
          user_message += "If installation fails:\n";
          user_message += "1. Run this application as Administrator, OR\n";
          user_message += "2. Disable Memory Integrity in Windows Security:\n";
          user_message += "   Settings > Privacy & Security > Windows Security > Device Security > Core isolation\n";
          user_message += "   Turn OFF 'Memory integrity', then restart your computer.";
        }
        else
        {
          user_message += "Please try one of these solutions:\n";
          user_message += "1. Run this application as Administrator\n";
          user_message += "2. Install TAP-Windows manually from: https://openvpn.net/community-downloads/";
        }

        OutputDebugStringA(("Initialization warning: " + user_message).c_str());
        result->Error("TAP_DRIVER_REQUIRED", user_message);
        return;
      }

      // Verify OpenVPN executable exists
      if (!std::filesystem::exists(openvpn_executable_path_))
      {
        if (!ExtractBundledOpenVPN())
        {
          result->Error("OPENVPN_NOT_FOUND",
                        "Failed to extract bundled OpenVPN from: " + GetBundledOpenVPNPath());
          return;
        }
      }

      result->Success(flutter::EncodableValue(true));
    }
    else if (method == "connect")
    {
      const auto *arguments = std::get_if<flutter::EncodableMap>(method_call.arguments());
      if (!arguments)
      {
        result->Error("INVALID_ARGUMENT", "Arguments must be a map");
        return;
      }

      auto config_it = arguments->find(flutter::EncodableValue("config"));
      if (config_it == arguments->end())
      {
        result->Error("INVALID_ARGUMENT", "Missing 'config' parameter");
        return;
      }

      try
      {
        const std::string config = std::get<std::string>(config_it->second);
        OutputDebugStringA(("Config length: " + std::to_string(config.length())).c_str());

        StartVPN(config);
        result->Success(flutter::EncodableValue(true));
      }
      catch (const std::bad_variant_access &)
      {
        result->Error("INVALID_ARGUMENT", "Config parameter must be a string");
      }
      catch (const std::exception &e)
      {
        std::string error_msg = e.what();
        OutputDebugStringA(("StartVPN exception: " + error_msg).c_str());

        result->Error("CONNECTION_FAILED",
                      MessageForDart("OpenVPN failed to start: " + error_msg, bundled_path_));
      }
      catch (...)
      {
        result->Error("CONNECTION_FAILED", "Unknown error starting VPN");
      }
    }
    else if (method == "disconnect")
    {
      // Answered only once StopVPN has returned: OpenVPN has been terminated
      // and has exited, or has been given its five seconds to. A caller that
      // awaits this and then quits the app is relying on exactly that, so the
      // reply must not be moved ahead of the teardown.
      //
      // StopVPN catches whatever goes wrong inside it, so this never answers
      // with an error: a stop that fails is only logged.
      try
      {
        StopVPN();
        result->Success(flutter::EncodableValue(true));
      }
      catch (const std::exception &e)
      {
        result->Error("DISCONNECTION_FAILED", e.what());
      }
    }
    else if (method == "status")
    {
      std::string status = GetCurrentStatus();
      result->Success(flutter::EncodableValue(status));
    }
    else if (method == "tunnelStatistics")
    {
      // Returns OpenVPN's --status file verbatim; parsed on the Dart side.
      // Guarded on a live process: the file outlives a session, so reading it
      // while disconnected would report the previous session's counters.
      if (!IsVPNRunning())
      {
        result->Success(flutter::EncodableValue());
        return;
      }
      // is_open() already covers a missing file, so no exists() pre-check.
      std::ifstream status_file(status_file_path_);
      if (!status_file.is_open())
      {
        result->Success(flutter::EncodableValue());
        return;
      }
      const std::string contents{std::istreambuf_iterator<char>(status_file),
                                 std::istreambuf_iterator<char>()};
      result->Success(contents.empty() ? flutter::EncodableValue() : flutter::EncodableValue(contents));
    }
    else if (method == "request_permission")
    {
      result->Success(flutter::EncodableValue(true));
    }
    else if (method == "checkTunnelConfiguration")
    {
      // On Windows, check if OpenVPN executable and TAP driver are available
      bool configured = std::filesystem::exists(openvpn_executable_path_) &&
                        IsTAPDriverInstalled();
      result->Success(flutter::EncodableValue(configured));
    }
    else if (method == "removeTunnelConfiguration")
    {
      StopVPN();
      result->Success(flutter::EncodableValue(true));
    }
    else if (method == "setupTunnel")
    {
      // On Windows, ensure OpenVPN is extracted and TAP driver is installed.
      // A failure is an error, not a false: nothing on the Dart side reads the
      // value, and the tunnel was reported as set up when it was not.
      try
      {
        if (!HasBundledFiles() && !ExtractBundledOpenVPN())
        {
          throw std::runtime_error("Failed to extract the bundled OpenVPN");
        }
        EnsureTAPDriver();
        result->Success(flutter::EncodableValue(true));
      }
      catch (const std::exception &e)
      {
        result->Error("TUNNEL_SETUP_FAILED", MessageForDart(e.what(), bundled_path_));
      }
    }
    else
    {
      result->NotImplemented();
    }
  }

  void OpenVpnDartPlugin::StartVPN(const std::string &config)
  {
    OutputDebugStringA(("StartVPN called with config length: " + std::to_string(config.length())).c_str());

    // Validate input
    if (config.empty())
    {
      throw std::invalid_argument("OpenVPN configuration cannot be empty");
    }

    if (config.length() > 1024 * 1024) // 1MB limit
    {
      throw std::invalid_argument("OpenVPN configuration too large (> 1MB)");
    }

    // Verify OpenVPN executable exists
    if (!std::filesystem::exists(openvpn_executable_path_))
    {
      throw std::runtime_error("OpenVPN executable not found at: " + openvpn_executable_path_);
    }

    // Ensure previous connection is fully stopped.
    //
    // Asked of what is actually left, not of the two flags alone. A monitor
    // thread that ends on an exception clears both, and leaves a thread that
    // has finished but is still joinable and an OpenVPN that may still be
    // running. Going by the flags, neither was cleaned up, and starting the
    // next monitor over the joinable one terminated the app.
    if (is_connected_ || is_monitoring_ || process_handle_ != nullptr || monitor_thread_.joinable())
    {
      OutputDebugStringA("Stopping previous VPN connection before starting new one");

      try
      {
        is_connected_ = false;

        // Wait for monitoring thread to exit
        StopMonitorThread();

        // Now call StopVPN to clean up process
        StopVPN();
      }
      catch (const std::exception &e)
      {
        OutputDebugStringA(("Error stopping previous connection: " + std::string(e.what())).c_str());
        // Continue anyway - try to start new connection
      }
    }

    // Create directories with error handling
    std::filesystem::path temp_dir = std::filesystem::path(bundled_path_) / "config";

    try
    {
      std::filesystem::create_directories(temp_dir);
    }
    catch (const std::filesystem::filesystem_error &e)
    {
      throw std::runtime_error("Failed to create config directory: " + std::string(e.what()));
    }

    config_file_path_ = (temp_dir / "client.ovpn").string();
    log_file_path_ = (temp_dir / "openvpn.log").string();
    status_file_path_ = (temp_dir / "openvpn-status.log").string();
    // openvpn.exe leaves its status file and log behind, so drop the previous
    // session's before this one starts writing. An OpenVPN that fails before it
    // opens its log would otherwise be explained by the old one.
    std::error_code remove_error;
    std::filesystem::remove(status_file_path_, remove_error);
    std::filesystem::remove(log_file_path_, remove_error);

    // Write config to file with error handling
    try
    {
      std::ofstream config_file(config_file_path_, std::ios::out | std::ios::trunc);
      if (!config_file.is_open())
      {
        throw std::runtime_error("Failed to open config file for writing: " + config_file_path_);
      }

      config_file << config;
      if (!config_file)
      {
        throw std::runtime_error("Failed to write config data to file");
      }

      config_file.close();
      OutputDebugStringA(("Config file written successfully: " + config_file_path_).c_str());
    }
    catch (const std::exception &e)
    {
      throw std::runtime_error("Error writing config file: " + std::string(e.what()));
    }

    // Clean up any existing pipes
    if (pipe_read_ != nullptr && pipe_read_ != INVALID_HANDLE_VALUE)
    {
      CloseHandle(pipe_read_);
      pipe_read_ = nullptr;
    }
    if (pipe_write_ != nullptr && pipe_write_ != INVALID_HANDLE_VALUE)
    {
      CloseHandle(pipe_write_);
      pipe_write_ = nullptr;
    }

    // Create pipe for reading OpenVPN output
    SECURITY_ATTRIBUTES sa = {0};
    sa.nLength = sizeof(SECURITY_ATTRIBUTES);
    sa.bInheritHandle = TRUE;
    sa.lpSecurityDescriptor = nullptr;

    if (!CreatePipe(&pipe_read_, &pipe_write_, &sa, 0))
    {
      DWORD error = GetLastError();
      throw std::runtime_error("Failed to create pipe. Error: " + std::to_string(error));
    }

    if (!SetHandleInformation(pipe_read_, HANDLE_FLAG_INHERIT, 0))
    {
      DWORD error = GetLastError();
      CloseHandle(pipe_read_);
      CloseHandle(pipe_write_);
      pipe_read_ = nullptr;
      pipe_write_ = nullptr;
      throw std::runtime_error("Failed to set pipe handle information. Error: " + std::to_string(error));
    }

    // Prepare command line with detailed logging
    std::string command_line = "\"" + openvpn_executable_path_ + "\"";
    command_line += " --config \"" + config_file_path_ + "\"";
    command_line += " --log \"" + log_file_path_ + "\"";
    // Byte counters for tunnelStatistics; refreshed on this interval (seconds).
    command_line += " --status \"" + status_file_path_ + "\" 5";
    command_line += " --verb 3";
    command_line += " --route-method exe"; // Use external routing method for Windows
    command_line += " --route-delay 2";    // Give Windows time to set up routes

    // Driver selection based on OS and DCO availability
    // Windows 11 has security features that can block TAP-Windows6
    // DCO (ovpn-dco) is kernel-integrated and compatible with Windows 11 security
    bool isWin11 = IsWindows11OrGreater();
    bool dcoSupported = SupportsDCO();

    if (isWin11 && dcoSupported)
    {
      command_line += " --windows-driver ovpn-dco";
      OutputDebugStringA("Windows 11 with DCO: Using ovpn-dco driver");
    }
    else if (isWin11 && !dcoSupported)
    {
      // Windows 11 without DCO - this may fail due to security features
      command_line += " --windows-driver tap-windows6";
      OutputDebugStringA("WARNING: Windows 11 without DCO support. TAP driver may be blocked by security features (HVCI/Memory Integrity).");
      OutputDebugStringA("Consider: 1) Upgrading to OpenVPN 2.6.9+ with DCO, or 2) Disabling Memory Integrity in Windows Security");
    }
    else
    {
      command_line += " --windows-driver tap-windows6";
      OutputDebugStringA("Windows 10: Using TAP-Windows6 driver");
    }

    OutputDebugStringA(("Starting OpenVPN with command: " + command_line).c_str());
    OutputDebugStringA(("Log file path: " + log_file_path_).c_str());

    // Setup process creation
    STARTUPINFOA si = {0};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.hStdOutput = pipe_write_;
    si.hStdError = pipe_write_;
    si.wShowWindow = SW_HIDE;

    ZeroMemory(&process_info_, sizeof(process_info_));

    // Create the OpenVPN process
    BOOL success = CreateProcessA(
        nullptr,
        const_cast<char *>(command_line.c_str()),
        nullptr,
        nullptr,
        TRUE, // Inherit handles
        // Suspended so that it is in the job before it runs: it cannot then
        // exit, or start a child, outside it.
        CREATE_NO_WINDOW | CREATE_SUSPENDED,
        nullptr,
        nullptr,
        &si,
        &process_info_);

    if (!success)
    {
      DWORD error = GetLastError();
      std::string error_msg = "Failed to start OpenVPN. Error code: " + std::to_string(error);

      // Add Windows 11 specific hints
      if (IsWindows11OrGreater())
      {
        error_msg += " [Windows 11 detected]";
      }

      // More detailed error codes
      switch (error)
      {
      case 740:
        error_msg += " (ERROR_ELEVATION_REQUIRED: Please run the app as Administrator)";
        break;
      case 5:
        error_msg += " (ERROR_ACCESS_DENIED: Security policy may be blocking OpenVPN)";
        if (IsWindows11OrGreater())
        {
          error_msg += ". Try disabling Memory Integrity in Windows Security settings";
        }
        break;
      case 2:
        error_msg += " (ERROR_FILE_NOT_FOUND: " + openvpn_executable_path_ + ")";
        break;
      case 193:
        error_msg += " (ERROR_BAD_EXE_FORMAT: Architecture mismatch or corrupt executable)";
        break;
      case 1450:
        error_msg += " (ERROR_NO_SYSTEM_RESOURCES: Insufficient system resources)";
        break;
      }

      OutputDebugStringA(error_msg.c_str());
      CloseHandle(pipe_read_);
      CloseHandle(pipe_write_);
      pipe_read_ = nullptr;
      pipe_write_ = nullptr;
      throw std::runtime_error(error_msg);
    }

    // Tied to the app from here on. Windows closes the job handle when the app
    // dies, however it dies, and closing it ends everything in the job.
    if (job_ == nullptr)
    {
      // Not fatal, and no worse than before there was a job: the tunnel still
      // stops on disconnect and when the plugin is destroyed. What is lost is
      // the backstop for an app that dies without doing either.
      OutputDebugStringA("No kill-on-close job: OpenVPN will outlive an app that dies without stopping it");
    }
    else if (!AssignProcessToJobObject(job_, process_info_.hProcess))
    {
      OutputDebugStringA(("OpenVPN could not be put in the kill-on-close job. Error: " +
                          std::to_string(GetLastError()))
                             .c_str());
    }
    ResumeThread(process_info_.hThread);

    OutputDebugStringA("OpenVPN process created successfully");
    process_handle_ = process_info_.hProcess;
    is_connected_ = true;

    // Check if process is still running and look for early errors
    if (WaitForSingleObject(process_handle_, kStartCheckMs) == WAIT_OBJECT_0)
    {
      DWORD exit_code = 0;
      GetExitCodeProcess(process_handle_, &exit_code);
      std::string exit_msg = "exit code " + std::to_string(exit_code);

      // Options are read in order and --config comes before --log, so what is
      // wrong with the config is printed and never reaches the log.
      std::ifstream log_file(log_file_path_);
      const std::string log{std::istreambuf_iterator<char>(log_file),
                            std::istreambuf_iterator<char>()};
      std::string reason = FailureReason(log);
      if (reason.empty())
      {
        reason = FailureReason(ReadAvailable(pipe_read_));
      }
      if (!reason.empty())
      {
        exit_msg += ", " + reason;
      }

      OutputDebugStringA(("Full error: " + exit_msg).c_str());

      // Process already exited - this is an error
      is_connected_ = false;
      CloseHandle(process_info_.hProcess);
      CloseHandle(process_info_.hThread);
      CloseHandle(pipe_read_);
      CloseHandle(pipe_write_);
      pipe_read_ = nullptr;
      pipe_write_ = nullptr;
      process_handle_ = nullptr;
      throw std::runtime_error(exit_msg);
    }

    // Update status and send to Flutter immediately
    {
      std::lock_guard<std::mutex> lock(status_mutex_);
      current_status_ = "connecting";
    }

    // Send initial connecting status to Flutter
    {
      std::lock_guard<std::mutex> lock(event_sink_mutex_);
      if (event_sink_)
      {
        OutputDebugStringA("Sending 'connecting' status to Flutter");
        event_sink_->Success(flutter::EncodableValue("connecting"));
      }
      else
      {
        OutputDebugStringA("Warning: event_sink is null, cannot send connecting status");
      }
    }

    // Start monitoring thread. Nothing of an earlier one is left by now -- see
    // the top of this function -- but assigning over a thread that is still
    // joinable terminates the app, so that is made sure of here and not
    // assumed.
    StopMonitorThread();
    monitor_stop_.Clear();
    is_monitoring_ = true;
    monitor_thread_ = std::thread(&OpenVpnDartPlugin::MonitorVPNStatus, this);
  }

  void OpenVpnDartPlugin::StopMonitorThread()
  {
    is_monitoring_ = false;
    monitor_stop_.Request();

    if (monitor_thread_.joinable())
    {
      OutputDebugStringA("Waiting for monitor thread to finish...");
      monitor_thread_.join();
      OutputDebugStringA("Monitor thread finished");
    }
  }

  void OpenVpnDartPlugin::StopVPN()
  {
    OutputDebugStringA("StopVPN called");

    try
    {
      // Send disconnecting status
      {
        std::lock_guard<std::mutex> lock(status_mutex_);
        current_status_ = "disconnecting";
      }

      {
        std::lock_guard<std::mutex> lock(event_sink_mutex_);
        if (event_sink_)
        {
          try
          {
            OutputDebugStringA("Sending 'disconnecting' status to Flutter");
            event_sink_->Success(flutter::EncodableValue("disconnecting"));
          }
          catch (const std::exception &e)
          {
            OutputDebugStringA(("Failed to send disconnecting status: " + std::string(e.what())).c_str());
          }
        }
      }

      // Terminate the process gracefully
      if (process_handle_ != nullptr)
      {
        OutputDebugStringA("Terminating OpenVPN process...");

        // Try graceful shutdown
        if (!TerminateProcess(process_handle_, 0))
        {
          DWORD error = GetLastError();
          OutputDebugStringA(("TerminateProcess failed with error: " + std::to_string(error)).c_str());
        }

        // Wait for process to exit with timeout
        DWORD wait_result = WaitForSingleObject(process_handle_, 5000);
        if (wait_result == WAIT_TIMEOUT)
        {
          OutputDebugStringA("Process did not exit within timeout, forcing termination");
        }

        // Clean up handles safely
        if (process_info_.hProcess != nullptr && process_info_.hProcess != INVALID_HANDLE_VALUE)
        {
          CloseHandle(process_info_.hProcess);
        }
        if (process_info_.hThread != nullptr && process_info_.hThread != INVALID_HANDLE_VALUE)
        {
          CloseHandle(process_info_.hThread);
        }

        process_handle_ = nullptr;
        ZeroMemory(&process_info_, sizeof(process_info_));
        OutputDebugStringA("Process terminated");
      }

      // Close pipes safely
      if (pipe_write_ != nullptr && pipe_write_ != INVALID_HANDLE_VALUE)
      {
        CloseHandle(pipe_write_);
        pipe_write_ = nullptr;
      }
      if (pipe_read_ != nullptr && pipe_read_ != INVALID_HANDLE_VALUE)
      {
        CloseHandle(pipe_read_);
        pipe_read_ = nullptr;
      }

      // Stop the monitoring thread and wait for it to finish. This runs on the
      // platform thread, which is why the monitor is woken and not waited out:
      // the window is frozen for as long as this takes.
      is_connected_ = false;
      StopMonitorThread();

      if (log_thread_.joinable())
      {
        OutputDebugStringA("Waiting for log thread to finish...");
        log_thread_.join();
        OutputDebugStringA("Log thread finished");
      }

      // Update status to disconnected
      {
        std::lock_guard<std::mutex> lock(status_mutex_);
        current_status_ = "disconnected";
      }

      // Send disconnected status
      {
        std::lock_guard<std::mutex> lock(event_sink_mutex_);
        if (event_sink_)
        {
          try
          {
            OutputDebugStringA("Sending 'disconnected' status to Flutter");
            event_sink_->Success(flutter::EncodableValue("disconnected"));
          }
          catch (const std::exception &e)
          {
            OutputDebugStringA(("Failed to send disconnected status: " + std::string(e.what())).c_str());
          }
        }
      }

      OutputDebugStringA("StopVPN completed successfully");
    }
    catch (const std::exception &e)
    {
      OutputDebugStringA(("Exception in StopVPN: " + std::string(e.what())).c_str());
      // Ensure flags are reset even on error
      is_connected_ = false;
      is_monitoring_ = false;
    }
    catch (...)
    {
      OutputDebugStringA("Unknown exception in StopVPN");
      is_connected_ = false;
      is_monitoring_ = false;
    }
  }

  void OpenVpnDartPlugin::MonitorVPNStatus()
  {
    OutputDebugStringA("MonitorVPNStatus thread started");

    try
    {
      std::string last_status = "";
      bool connection_established = false;

      // Give the "connecting" status time to be sent and processed
      monitor_stop_.WaitFor(std::chrono::milliseconds(100));

      while (is_monitoring_ && is_connected_)
      {
        // Check if we should stop monitoring
        if (!is_monitoring_ || !is_connected_)
        {
          OutputDebugStringA("Monitoring flags set to false, exiting thread");
          break;
        }

        // Check if process is still running
        if (process_handle_ != nullptr)
        {
          DWORD exit_code;
          if (GetExitCodeProcess(process_handle_, &exit_code))
          {
            if (exit_code != STILL_ACTIVE)
            {
              OutputDebugStringA(("Process exited with code " + std::to_string(exit_code)).c_str());
              // Process terminated unexpectedly
              is_connected_ = false;
              {
                std::lock_guard<std::mutex> lock(status_mutex_);
                current_status_ = "disconnected";
              }

              {
                std::lock_guard<std::mutex> sink_lock(event_sink_mutex_);
                if (event_sink_)
                {
                  event_sink_->Success(flutter::EncodableValue("disconnected"));
                }
              }
              break;
            }
          }
        }

        // Read log file to detect connection status
        if (std::filesystem::exists(log_file_path_))
        {
          try
          {
            std::ifstream log_file(log_file_path_);
            if (!log_file.is_open())
            {
              OutputDebugStringA("Failed to open log file");
            }
            else
            {
              std::string line;
              std::string new_status = "connecting"; // Default to connecting if no specific state found

              while (std::getline(log_file, line))
              {
                // Look for connection indicators
                if (line.find("Initialization Sequence Completed") != std::string::npos)
                {
                  new_status = "connected";
                  connection_established = true;
                  OutputDebugStringA("VPN connection established!");
                }
                else if (line.find("CONNECTED") != std::string::npos &&
                         line.find("SUCCESS") != std::string::npos)
                {
                  new_status = "connected";
                  connection_established = true;
                }
                else if (line.find("CONNECTION_TIMEOUT") != std::string::npos ||
                         line.find("AUTH_FAILED") != std::string::npos)
                {
                  new_status = "error";
                  OutputDebugStringA("VPN connection error detected");
                }
                else if (line.find("TCP/UDP: Preserving recently used remote") != std::string::npos)
                {
                  // During initial connection, this is part of connecting process
                  // Only treat as reconnecting if we were already connected
                  if (connection_established)
                  {
                    new_status = "connecting"; // Treat reconnect as connecting
                    OutputDebugStringA("VPN reconnecting");
                  }
                }
              }
              log_file.close();

              if (new_status != last_status)
              {
                last_status = new_status;
                OutputDebugStringA(("Status changed to: " + new_status).c_str());

                {
                  std::lock_guard<std::mutex> lock(status_mutex_);
                  current_status_ = new_status;
                }

                {
                  std::lock_guard<std::mutex> sink_lock(event_sink_mutex_);
                  if (event_sink_)
                  {
                    event_sink_->Success(flutter::EncodableValue(new_status));
                  }
                  else
                  {
                    OutputDebugStringA("event_sink is null, cannot send status update");
                  }
                }
              }
            }
          }
          catch (const std::exception &e)
          {
            OutputDebugStringA(("Error reading log file: " + std::string(e.what())).c_str());
          }
        }

        // Check every second, or stop at once when asked to. Whoever stops
        // this thread is waiting for it on the platform thread.
        monitor_stop_.WaitFor(std::chrono::milliseconds(1000));
      }

      OutputDebugStringA("MonitorVPNStatus thread exiting normally");
    }
    catch (const std::exception &e)
    {
      OutputDebugStringA(("Exception in MonitorVPNStatus: " + std::string(e.what())).c_str());

      // Update status to error on exception
      try
      {
        std::lock_guard<std::mutex> lock(status_mutex_);
        current_status_ = "disconnected";
      }
      catch (...)
      {
      }

      try
      {
        std::lock_guard<std::mutex> sink_lock(event_sink_mutex_);
        if (event_sink_)
        {
          event_sink_->Success(flutter::EncodableValue("disconnected"));
        }
      }
      catch (...)
      {
      }

      is_monitoring_ = false;
      is_connected_ = false;
    }
    catch (...)
    {
      OutputDebugStringA("Unknown exception in MonitorVPNStatus thread");
      is_monitoring_ = false;
      is_connected_ = false;
    }

    OutputDebugStringA("MonitorVPNStatus thread terminated");
  }

  std::string OpenVpnDartPlugin::GetCurrentStatus()
  {
    std::lock_guard<std::mutex> lock(status_mutex_);
    return current_status_;
  }

  bool OpenVpnDartPlugin::IsVPNRunning()
  {
    return is_connected_ && process_handle_ != nullptr;
  }

  std::unique_ptr<flutter::StreamHandlerError<flutter::EncodableValue>>
  OpenVpnDartPlugin::OnListenInternal(
      const flutter::EncodableValue *arguments,
      std::unique_ptr<flutter::EventSink<flutter::EncodableValue>> &&events)
  {
    std::lock_guard<std::mutex> lock(event_sink_mutex_);
    event_sink_ = std::move(events);

    // Always send current status when stream listener attaches
    if (event_sink_)
    {
      std::string status = GetCurrentStatus();
      OutputDebugStringA(("Sending initial status on stream listen: " + status).c_str());
      event_sink_->Success(flutter::EncodableValue(status));
    }

    return nullptr;
  }

  std::unique_ptr<flutter::StreamHandlerError<flutter::EncodableValue>>
  OpenVpnDartPlugin::OnCancelInternal(const flutter::EncodableValue *arguments)
  {
    std::lock_guard<std::mutex> lock(event_sink_mutex_);
    event_sink_.reset();
    return nullptr;
  }

} // namespace openvpn_dart
