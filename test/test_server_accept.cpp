#include <native_streaming/server.hpp>
#include <gtest/gtest.h>
#include <native_streaming/logging.hpp>
#include "test_base.hpp"
#include "test_connection.hpp"
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/write.hpp>
#include <array>
#include <chrono>
#include <future>
#include <ostream>
#include <string>
#include <thread>

using namespace daq::native_streaming;

namespace raw_connection
{

enum class RawConnectionResult
{
    /// TCP connection to the server could not be established
    ConnectFailed,
    /// Server sent response bytes
    Responded,
    /// Server closed or reset the connection without sending a response
    DroppedByServer,
    /// Server neither responded nor closed the connection - the client's timeout reached instead
    TimedOut
};

std::ostream& operator<<(std::ostream& os, RawConnectionResult result)
{
    switch (result)
    {
        case RawConnectionResult::ConnectFailed:
            return os << "ConnectFailed";
        case RawConnectionResult::Responded:
            return os << "Responded";
        case RawConnectionResult::DroppedByServer:
            return os << "DroppedByServer";
        case RawConnectionResult::TimedOut:
            return os << "TimedOut";
    }
    return os;
}

/// Pre-upgrade accept phase is exercised with a plain TCP socket so arbitrary bytes can be sent.
/// Async reads are completed by an io_context already running on another thread.
class RawTcpConnection
{
public:
    RawTcpConnection(boost::asio::io_context& ioContext, const boost::asio::ip::tcp::endpoint& endpoint)
        : socket(ioContext)
    {
        socket.connect(endpoint, connectError);
    }

    bool isConnected() const
    {
        return !connectError;
    }

    /// Sends the payload and waits for the server's reaction
    RawConnectionResult exchange(const std::string& payload, std::chrono::milliseconds ioTimeout)
    {
        if (connectError)
            return RawConnectionResult::ConnectFailed;

        boost::system::error_code writeError;
        boost::asio::write(socket, boost::asio::buffer(payload), writeError);
        if (writeError)
            return RawConnectionResult::DroppedByServer;

        return readFromServer(ioTimeout);
    }

    /// Sends the payload without waiting for the server's reaction
    bool send(const std::string& payload)
    {
        boost::system::error_code writeError;
        boost::asio::write(socket, boost::asio::buffer(payload), writeError);
        return !connectError && !writeError;
    }

    /// Tries read bytes from server response
    RawConnectionResult readFromServer(std::chrono::milliseconds ioTimeout)
    {
        if (connectError)
            return RawConnectionResult::ConnectFailed;

        // The buffer is owned by the handler too, so a read still pending after a give-up never writes to freed memory
        auto responseData = std::make_shared<std::array<char, 4096>>();
        auto readPromise = std::make_shared<std::promise<std::pair<boost::system::error_code, size_t>>>();
        auto readFuture = readPromise->get_future();
        socket.async_read_some(boost::asio::buffer(*responseData),
                               [readPromise, responseData](const boost::system::error_code& ec, size_t size)
                               { readPromise->set_value({ec, size}); });

        if (readFuture.wait_for(ioTimeout) != std::future_status::ready)
        {
            // close on the io thread to cancel the pending read, then give its handler a bounded time to complete;
            // never wait unbounded - a cancellation that does not complete must fail the test, not hang it
            boost::asio::post(socket.get_executor(),
                              [this]()
                              {
                                  boost::system::error_code ignored;
                                  socket.close(ignored);
                              });
            readFuture.wait_for(ioTimeout);
            return RawConnectionResult::TimedOut;
        }

        const auto [readError, bytesRead] = readFuture.get();
        if (readError || bytesRead == 0)
            return RawConnectionResult::DroppedByServer;

        const std::string response(responseData->data(), bytesRead);
        firstResponseLine = response.substr(0, response.find("\r\n"));
        return RawConnectionResult::Responded;
    }

    std::string firstResponseLine;

private:
    boost::asio::ip::tcp::socket socket;
    boost::system::error_code connectError;
};

} // namespace raw_connection

using namespace raw_connection;

class ServerAcceptTest : public TestBase
{
public:
    /// Drops created session
    const OnNewSessionCallback onUnusedSessionCallback = [](std::shared_ptr<Session>) {};

    /// Everyone is authenticated by default
    const OnAuthenticateCallback onAuthenticateCallback = [](const Authentication& authentication, std::shared_ptr<void>& userContextOut)
    { return true; };

    void SetUp() override
    {
        server = std::make_shared<Server>(onUnusedSessionCallback, onAuthenticateCallback, ioContextPtrServer, logCallback);
        ASSERT_EQ(server->start(CONNECTION_PORT), boost::system::error_code());
    }

    void TearDown() override
    {
        server->stop();
    }

    std::string upgradeToWebsocketRequest() const
    {
        return "GET / HTTP/1.1\r\n"
               "Host: " + CONNECTION_HOST + "\r\n"
               "Upgrade: websocket\r\n"
               "Connection: Upgrade\r\n"
               "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
               "Sec-WebSocket-Version: 13\r\n"
               "\r\n";
    }

    /// Bytes which are not a valid HTTP request; the parser consumes none of them and fails
    std::string malformedRequest() const
    {
        using namespace std::string_literals;
        return "\x00\x01\x02not-http garbage\r\n\r\n"s;
    }

    boost::asio::ip::tcp::endpoint serverEndpoint() const
    {
        return {boost::asio::ip::make_address(CONNECTION_HOST), CONNECTION_PORT};
    }

    const std::chrono::milliseconds TEST_TIMEOUT = std::chrono::milliseconds(2000);

    /// Status line of the server's response to a successful websocket upgrade request
    const std::string UPGRADE_RESPONSE_STATUS_LINE = "HTTP/1.1 101 Switching Protocols";

    std::shared_ptr<Server> server;
};

// A client sending a malformed non-HTTP request must not affect the upgrade of the connections following it
TEST_F(ServerAcceptTest, MalformedRequestDoesNotPoisonLaterConnections)
{
    {
        RawTcpConnection valid(*ioContextPtrClient, serverEndpoint());
        ASSERT_TRUE(valid.isConnected());
        ASSERT_EQ(valid.exchange(upgradeToWebsocketRequest(), TEST_TIMEOUT), RawConnectionResult::Responded);
        ASSERT_EQ(valid.firstResponseLine, UPGRADE_RESPONSE_STATUS_LINE);
    }

    {
        RawTcpConnection poison(*ioContextPtrClient, serverEndpoint());
        ASSERT_TRUE(poison.isConnected());
        ASSERT_EQ(poison.exchange(malformedRequest(), TEST_TIMEOUT), RawConnectionResult::DroppedByServer);
    }

    {
        RawTcpConnection retest(*ioContextPtrClient, serverEndpoint());
        ASSERT_TRUE(retest.isConnected());
        ASSERT_EQ(retest.exchange(upgradeToWebsocketRequest(), TEST_TIMEOUT), RawConnectionResult::Responded);
        ASSERT_EQ(retest.firstResponseLine, UPGRADE_RESPONSE_STATUS_LINE);
    }
}

// A request announcing a body must be dropped right after its headers, without the server waiting to buffer the body
TEST_F(ServerAcceptTest, RequestWithBodyIsDropped)
{
    std::string request = upgradeToWebsocketRequest();
    // Announce a 1 MB body after the headers, but send none of it
    request.insert(request.size() - 2, "Content-Length: 1048576\r\n");

    RawTcpConnection withBody(*ioContextPtrClient, serverEndpoint());
    ASSERT_TRUE(withBody.isConnected());
    // Well below the 5 s pre-upgrade read timeout: only an immediate rejection passes
    ASSERT_EQ(withBody.exchange(request, TEST_TIMEOUT), RawConnectionResult::DroppedByServer);
}

// A client connecting without sending a request must not block the upgrade of other connections
TEST_F(ServerAcceptTest, SilentClientDoesNotBlockOtherConnections)
{
    RawTcpConnection silent(*ioContextPtrClient, serverEndpoint());
    ASSERT_TRUE(silent.isConnected());

    RawTcpConnection other(*ioContextPtrClient, serverEndpoint());
    ASSERT_TRUE(other.isConnected());
    ASSERT_EQ(other.exchange(upgradeToWebsocketRequest(), TEST_TIMEOUT), RawConnectionResult::Responded);
    ASSERT_EQ(other.firstResponseLine, UPGRADE_RESPONSE_STATUS_LINE);
}

// A client connecting without sending a request must be disconnected by the server eventually
TEST_F(ServerAcceptTest, SilentClientIsDisconnected)
{
    RawTcpConnection silent(*ioContextPtrClient, serverEndpoint());
    ASSERT_TRUE(silent.isConnected());
    ASSERT_EQ(silent.readFromServer(std::chrono::seconds(10)), RawConnectionResult::DroppedByServer);
}

/// The start of a TLS record carrying a ClientHello: content type 22, version 3.1, the record length (47), the
/// handshake type 1, the ClientHello length (43), then the version 3.3 the client offers
std::string clientHelloStart()
{
    using namespace std::string_literals;
    return "\x16\x03\x01\x00\x2f\x01\x00\x00\x2b\x03\x03"s;
}

// A client starting a TLS handshake on a plaintext listener gets a reply instead of a reset. Its TLS layer fails
// to read the reply, which tells the client that the port does not serve TLS
TEST_F(ServerAcceptTest, TlsHandshakeIsAnswered)
{
    RawTcpConnection tlsClient(*ioContextPtrClient, serverEndpoint());
    ASSERT_TRUE(tlsClient.isConnected());
    ASSERT_EQ(tlsClient.exchange(clientHelloStart(), TEST_TIMEOUT), RawConnectionResult::Responded);
    ASSERT_EQ(tlsClient.firstResponseLine, "HTTP/1.1 400 Bad Request");
}

// The server reads on until it can tell a ClientHello which arrives in parts
TEST_F(ServerAcceptTest, TlsHandshakeInPartsIsAnswered)
{
    const auto clientHello = clientHelloStart();

    RawTcpConnection tlsClient(*ioContextPtrClient, serverEndpoint());
    ASSERT_TRUE(tlsClient.isConnected());
    ASSERT_TRUE(tlsClient.send(clientHello.substr(0, 1)));
    // gives the server the time to read the first byte on its own
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    ASSERT_EQ(tlsClient.exchange(clientHello.substr(1), TEST_TIMEOUT), RawConnectionResult::Responded);
    ASSERT_EQ(tlsClient.firstResponseLine, "HTTP/1.1 400 Bad Request");
}

#if NATIVE_STREAMING_ENABLE_TLS

/// The same checks for a TLS listener. The silent client opens a TCP connection and never starts the TLS handshake.
class TlsServerAcceptTest : public ConnectionTestTlsDefaults
{
public:
    void SetUp() override
    {
        transportMode = TransportMode::Tls;
        ConnectionTestTlsDefaults::SetUp();
    }

    boost::asio::ip::tcp::endpoint serverEndpoint() const
    {
        return {boost::asio::ip::make_address(CONNECTION_HOST), CONNECTION_PORT};
    }

    /// Shorter than the 5 s the server gives a silent connection
    const std::chrono::milliseconds TEST_TIMEOUT = std::chrono::milliseconds(2000);
};

// A client connecting to the TLS port without starting the TLS handshake must not block other connections
TEST_F(TlsServerAcceptTest, SilentClientDoesNotBlockOtherConnections)
{
    auto server = createServer();

    RawTcpConnection silent(*ioContextPtrClient, serverEndpoint());
    ASSERT_TRUE(silent.isConnected());

    auto client = createClient();
    client->connect();

    ASSERT_EQ(clientConnectedFuture.wait_for(TEST_TIMEOUT), std::future_status::ready);
    ASSERT_EQ(serverConnectedFuture.wait_for(TEST_TIMEOUT), std::future_status::ready);
}

// A client connecting to the TLS port without starting the TLS handshake must be disconnected by the server eventually
TEST_F(TlsServerAcceptTest, SilentClientIsDisconnected)
{
    auto server = createServer();

    RawTcpConnection silent(*ioContextPtrClient, serverEndpoint());
    ASSERT_TRUE(silent.isConnected());
    ASSERT_EQ(silent.readFromServer(std::chrono::seconds(10)), RawConnectionResult::DroppedByServer);
}

// A client sending a plaintext request to the TLS port is told in plain text to switch to TLS
TEST_F(TlsServerAcceptTest, PlaintextRequestIsAnswered)
{
    auto server = createServer();

    RawTcpConnection plaintext(*ioContextPtrClient, serverEndpoint());
    ASSERT_TRUE(plaintext.isConnected());
    ASSERT_EQ(plaintext.exchange("GET / HTTP/1.1\r\nHost: " + CONNECTION_HOST + "\r\n\r\n", TEST_TIMEOUT),
              RawConnectionResult::Responded);
    ASSERT_EQ(plaintext.firstResponseLine, "HTTP/1.1 426 Upgrade Required");
}

#endif
