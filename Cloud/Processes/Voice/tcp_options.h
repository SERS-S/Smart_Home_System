#pragma once

#include <boost/asio/ip/tcp.hpp>
#include <boost/system/system_error.hpp>

#if defined(__linux__)
#include <cerrno>
#include <netinet/tcp.h>
#include <sys/socket.h>
#endif

namespace voice
{
inline void configure_tcp(boost::asio::ip::tcp::socket& socket)
{
    socket.set_option(boost::asio::ip::tcp::no_delay(true));
    socket.set_option(boost::asio::ip::tcp::socket::keep_alive(true));

#if defined(__linux__)
    // A reset/unplugged ESP32 may disappear without a FIN/RST. Detect dead
    // peers independently of the 24-hour WebSocket application idle timeout.
    const auto option = [&socket](int name, int value) {
        if (::setsockopt(socket.native_handle(), IPPROTO_TCP, name,
                         &value, sizeof(value)) != 0) {
            throw boost::system::system_error(
                errno, boost::system::generic_category(), "Voice TCP keepalive");
        }
    };
    option(TCP_KEEPIDLE, 60);
    option(TCP_KEEPINTVL, 15);
    option(TCP_KEEPCNT, 3);
    option(TCP_USER_TIMEOUT, 105000);
#endif
}
} // namespace voice
