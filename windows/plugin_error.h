#ifndef FLUTTER_PLUGIN_OPENVPN_DART_PLUGIN_ERROR_H_
#define FLUTTER_PLUGIN_OPENVPN_DART_PLUGIN_ERROR_H_

#include <exception>
#include <string>
#include <utility>

namespace openvpn_dart
{

    // Owns its message: under Flutter's _HAS_EXCEPTIONS=0 std::runtime_error keeps only a pointer.
    class PluginError : public std::exception
    {
    public:
        explicit PluginError(std::string message) : message_(std::move(message)) {}

        const char *what() const noexcept override { return message_.c_str(); }

    private:
        std::string message_;
    };

} // namespace openvpn_dart

#endif // FLUTTER_PLUGIN_OPENVPN_DART_PLUGIN_ERROR_H_
