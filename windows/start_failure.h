#ifndef FLUTTER_PLUGIN_OPENVPN_DART_START_FAILURE_H_
#define FLUTTER_PLUGIN_OPENVPN_DART_START_FAILURE_H_

#include <cctype>
#include <cstddef>
#include <sstream>
#include <string>

namespace openvpn_dart
{

    // The line in |output| that says why OpenVPN exited, without its
    // timestamp. Empty if there is none.
    //
    // OpenVPN exits on the first fatal error, so that is the last thing it
    // prints, short of the fixed lines it signs off with.
    inline std::string FailureReason(const std::string &output)
    {
        // "2026-12-24 10:56:21 "
        constexpr size_t kTimestampLength = 20;

        std::istringstream lines(output);
        std::string line;
        std::string reason;
        while (std::getline(lines, line))
        {
            if (line.size() >= kTimestampLength && line[4] == '-' && line[7] == '-' &&
                line[10] == ' ' && line[13] == ':' && line[16] == ':' && line[19] == ' ')
            {
                line.erase(0, kTimestampLength);
            }
            while (!line.empty() && std::isspace(static_cast<unsigned char>(line.back())))
            {
                line.pop_back();
            }
            if (line.empty() ||
                line == "Use --help for more information." ||
                line == "Exiting due to fatal error" ||
                line.find("process exiting") != std::string::npos)
            {
                continue;
            }
            reason = line;
        }
        return reason;
    }

    // |message| as it may be sent to Dart.
    //
    // The codec takes only UTF-8 and throws on anything else, while Windows
    // words its errors in the system code page. |data_path| goes because it
    // holds the user's name, and host apps report these messages. The length is
    // cut last: cut before, a path it went through would no longer be found.
    inline std::string MessageForDart(std::string message, const std::string &data_path)
    {
        constexpr size_t kMaxMessageLength = 1000;

        if (!data_path.empty())
        {
            for (size_t at = message.find(data_path); at != std::string::npos;
                 at = message.find(data_path, at))
            {
                message.erase(at, data_path.size());
            }
        }
        for (char &c : message)
        {
            if (static_cast<unsigned char>(c) > 127)
            {
                c = '?';
            }
        }
        return message.substr(0, kMaxMessageLength);
    }

    inline bool DcoAdaptersBusy(const std::string &reason)
    {
        return reason.find("All ovpn-dco adapters on this system are currently in use or disabled") !=
               std::string::npos;
    }

} // namespace openvpn_dart

#endif // FLUTTER_PLUGIN_OPENVPN_DART_START_FAILURE_H_
