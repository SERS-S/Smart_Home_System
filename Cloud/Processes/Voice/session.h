#pragma once

#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/websocket.hpp>

#include <vosk_api.h>
#include "mqtt_publisher.h"
#include "tcp_options.h"

#include <chrono>
#include <cstddef>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>

namespace voice
{
namespace net = boost::asio;
namespace beast = boost::beast;
namespace websocket = beast::websocket;
using tcp = net::ip::tcp;
using Recognizer = std::unique_ptr<VoskRecognizer, decltype(&vosk_recognizer_free)>;

constexpr std::size_t SAMPLE_RATE = 16000;
constexpr std::size_t ENDPOINT_GRACE_MS = 1000;
constexpr auto IDLE_TIMEOUT = std::chrono::hours(24);

// Each socket uses its own strand: sessions may run in parallel, but operations
// on one WebSocket and its recognizer must never overlap.
class Session : public std::enable_shared_from_this<Session>
{
    websocket::stream<tcp::socket> ws_;
    VoskModel* model_;
    MqttPublisher& publisher_;
    Recognizer recognizer_{nullptr, &vosk_recognizer_free};
    beast::flat_buffer buffer_;
    std::size_t endpoint_samples_ = 0;

    void fail(const char* message)
    {
        std::cerr << "Voice session: " << message << '\n';
        beast::error_code ignored;
        ws_.next_layer().close(ignored);
    }

    void read()
    {
        buffer_.consume(buffer_.size());
        ws_.async_read(buffer_, beast::bind_front_handler(
            &Session::on_read, shared_from_this()));
    }

    void on_accept(beast::error_code ec)
    {
        if (ec) {
            fail(ec.message().c_str());
            return;
        }

        try {
            recognizer_.reset(vosk_recognizer_new(model_, static_cast<float>(SAMPLE_RATE)));
            if (!recognizer_) {
                throw std::runtime_error("Cannot create recognizer");
            }
            read();
        } catch (const std::exception& e) {
            fail(e.what());
        }
    }

    void finish()
    {
        // Publish the remaining phrase on stop, normal close, or idle timeout.
        const std::string tail = vosk_recognizer_final_result(recognizer_.get());
        std::cout << "Final: " << tail << '\n';
        publisher_.publish_result(tail);

        if (ws_.is_open()) {
            ws_.async_close(websocket::close_code::normal,
                [self = shared_from_this()](beast::error_code ec) {
                    if (ec) self->fail(ec.message().c_str());
                });
        }
    }

    void on_read(beast::error_code ec, std::size_t)
    {
        try {
            if (ec == websocket::error::closed || ec == beast::error::timeout) {
                if (ec == beast::error::timeout) {
                    std::cout << "Voice session: idle timeout, connection closed\n";
                }
                finish();
                return;
            }
            if (ec) {
                fail(ec.message().c_str());
                return;
            }

            // Preserve all PCM bytes, including zeros.
            const std::string data = beast::buffers_to_string(buffer_.data());
            if (ws_.got_text()) {
                if (data == "stop") {
                    finish();
                    return;
                }
                throw std::runtime_error("Unexpected text message");
            }
            if (data.empty() || data.size() % 2 != 0) {
                throw std::runtime_error("Invalid PCM fragment");
            }

            const int status = vosk_recognizer_accept_waveform(
                recognizer_.get(), data.data(), static_cast<int>(data.size()));
            if (status < 0) {
                throw std::runtime_error("Recognition failed");
            }

            // Count PCM duration, not the time between arriving fragments.
            endpoint_samples_ = status == 1 ? endpoint_samples_ + data.size() / 2 : 0;
            if (status == 1 && endpoint_samples_ * 1000 >= SAMPLE_RATE * ENDPOINT_GRACE_MS) {
                const std::string result = vosk_recognizer_result(recognizer_.get());
                endpoint_samples_ = 0;
                std::cout << "Result: " << result << '\n';
                publisher_.publish_result(result);
            } else {
                const std::string partial = vosk_recognizer_partial_result(recognizer_.get());
                std::cout << "Partial: " << partial << '\n';
            }
            read();
        } catch (const std::exception& e) {
            fail(e.what());
        }
    }

public:
    Session(tcp::socket socket, VoskModel* model, MqttPublisher& publisher,
            std::chrono::steady_clock::duration idle_timeout = IDLE_TIMEOUT)
        : ws_(std::move(socket)), model_(model), publisher_(publisher)
    {
        configure_tcp(ws_.next_layer());
        ws_.read_message_max(3200);
        // Beast enforces these deadlines only for asynchronous operations.
        // Incoming data/control frames count as activity. Do not send automatic
        // pings: a silent client must be disconnected after one idle interval.
        ws_.set_option(websocket::stream_base::timeout{
            std::chrono::seconds(30), idle_timeout, false});
    }

    void run()
    {
        ws_.async_accept(beast::bind_front_handler(
            &Session::on_accept, shared_from_this()));
    }
};
} // namespace voice
