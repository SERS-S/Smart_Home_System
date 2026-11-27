#include "session.h"

#include <algorithm>
#include <thread>

namespace net = boost::asio;
using tcp = net::ip::tcp;

void accept_connections(tcp::acceptor& acceptor, VoskModel* model,
                        voice::MqttPublisher& publisher,
                        std::chrono::steady_clock::duration idle_timeout = voice::IDLE_TIMEOUT)
{
    acceptor.async_accept(net::make_strand(acceptor.get_executor()),
        [&acceptor, model, &publisher, idle_timeout](boost::system::error_code ec, tcp::socket socket) {
            if (ec == net::error::operation_aborted) return;
            if (ec) {
                std::cerr << "Voice accept: " << ec.message() << '\n';
            } else {
                try {
                    std::make_shared<voice::Session>(std::move(socket), model, publisher, idle_timeout)->run();
                } catch (const std::exception& e) {
                    std::cerr << "Voice session: " << e.what() << '\n';
                }
            }
            accept_connections(acceptor, model, publisher, idle_timeout);
        });
}

int main(int argc, char** argv)
{
    if (argc != 2) {
        std::cerr << "Usage: shs_cloud_voice <model-directory>\n";
        return 1;
    }

    try {
        const std::string listener_address = REMOTE_VOICE_HOST;
        const unsigned short listener_port = REMOTE_VOICE_PORT;

        std::unique_ptr<VoskModel, decltype(&vosk_model_free)> model(
            vosk_model_new(argv[1]), &vosk_model_free);
        if (!model) {
            throw std::runtime_error("Cannot load model");
        }

        voice::MqttPublisher publisher;
        net::io_context io;
        tcp::resolver resolver(io);
        const auto endpoints = resolver.resolve(listener_address,
            std::to_string(listener_port), tcp::resolver::passive);
        auto endpoint = endpoints.begin()->endpoint();
        for (const auto& candidate : endpoints) {
            if (candidate.endpoint().address().is_v4()) {
                endpoint = candidate.endpoint();
                break;
            }
        }

        tcp::acceptor acceptor(io, endpoint);
        std::cout << "Voice WebSocket listening on " << acceptor.local_endpoint() << std::endl;
        accept_connections(acceptor, model.get(), publisher);

        const auto worker_count = std::max(2u, std::thread::hardware_concurrency());
        net::thread_pool workers(worker_count);
        for (unsigned int i = 0; i < worker_count; ++i) {
            net::post(workers, [&io] { io.run(); });
        }
        workers.join();
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
    return 0;
}
