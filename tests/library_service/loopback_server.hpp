#pragma once

#include <QByteArray>
#include <QHostAddress>
#include <QObject>
#include <QSslConfiguration>
#include <QSslServer>
#include <QSslSocket>
#include <QTcpServer>
#include <QTcpSocket>

#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

/// An HTTP/1.1 server on the loopback interface, in the test's thread, that records each request and answers it from a
/// script (docs/library-browser.md §9). It reads only a request's head: MoTrack's requests have no body.
namespace motrack::library_service::testing
{

struct RecordedRequest
{
    std::string method{};
    std::string target{}; ///< The request target as sent: a path and query, or an absolute URL to a proxy.
    /// Each header as sent, its name in lower case, in order.
    std::vector<std::pair<std::string, std::string>> headers{};

    [[nodiscard]] std::optional<std::string> header(const std::string& lowerName) const
    {
        for (const auto& [name, value] : headers)
        {
            if (name == lowerName)
            {
                return value;
            }
        }
        return std::nullopt;
    }
};

struct ScriptedResponse
{
    /// The bytes to send: a status line, headers and a body. Empty: send nothing and keep the connection open.
    QByteArray bytes{};
    /// Close the connection after sending.
    bool close = true;
};

class LoopbackServer final : public QObject
{
  public:
    using Script = std::function<ScriptedResponse(const RecordedRequest&)>;

    /// A plain server; with `tls`, every connection is encrypted with that configuration first. With `silent`, a
    /// connection is accepted and never read or answered.
    explicit LoopbackServer(Script script, std::optional<QSslConfiguration> tls = std::nullopt, bool silent = false)
        : m_Script(std::move(script)), m_Silent(silent)
    {
        if (tls)
        {
            auto server = std::make_unique<QSslServer>();
            server->setSslConfiguration(*tls);
            m_Server = std::move(server);
        }
        else
        {
            m_Server = std::make_unique<QTcpServer>();
        }
        connect(m_Server.get(), &QTcpServer::pendingConnectionAvailable, this, &LoopbackServer::accept);
        m_Listening = m_Server->listen(QHostAddress::LocalHost);
    }

    [[nodiscard]] bool listening() const noexcept
    {
        return m_Listening;
    }
    [[nodiscard]] quint16 port() const
    {
        return m_Server->serverPort();
    }
    [[nodiscard]] const std::vector<RecordedRequest>& requests() const noexcept
    {
        return m_Requests;
    }
    [[nodiscard]] int connections() const noexcept
    {
        return m_Connections;
    }

    /// A complete response with `Content-Length`.
    static QByteArray response(int status, const QByteArray& reason, const QByteArray& headers, const QByteArray& body)
    {
        return "HTTP/1.1 " + QByteArray::number(status) + " " + reason + "\r\n" + headers +
               "Content-Length: " + QByteArray::number(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
    }

  private:
    void accept()
    {
        while (auto* socket = m_Server->nextPendingConnection())
        {
            ++m_Connections;
            socket->setParent(this);
            if (m_Silent)
            {
                continue;
            }
            connect(socket, &QTcpSocket::readyRead, this, [this, socket] { read(socket); });
            connect(socket,
                    &QTcpSocket::disconnected,
                    this,
                    [this, socket]
                    {
                        m_Buffers.erase(socket);
                        socket->deleteLater();
                    });
            read(socket);
        }
    }

    void read(QTcpSocket* socket)
    {
        auto& buffer = m_Buffers[socket];
        buffer += socket->readAll();
        while (true)
        {
            const auto end = buffer.indexOf("\r\n\r\n");
            if (end < 0)
            {
                return;
            }
            const auto head = buffer.left(end);
            buffer.remove(0, end + 4);
            RecordedRequest request;
            const auto lines = head.split('\n');
            const auto requestLine = lines.value(0).trimmed().split(' ');
            request.method = requestLine.value(0).toStdString();
            request.target = requestLine.value(1).toStdString();
            for (qsizetype index = 1; index < lines.size(); ++index)
            {
                const auto line = lines[index].trimmed();
                const auto colon = line.indexOf(':');
                if (colon > 0)
                {
                    request.headers.emplace_back(line.left(colon).trimmed().toLower().toStdString(),
                                                 line.mid(colon + 1).trimmed().toStdString());
                }
            }
            m_Requests.push_back(request);
            const auto answer = m_Script(request);
            if (answer.bytes.isEmpty())
            {
                return;
            }
            socket->write(answer.bytes);
            if (answer.close)
            {
                socket->disconnectFromHost();
                return;
            }
        }
    }

    Script m_Script;
    bool m_Silent = false;
    bool m_Listening = false;
    int m_Connections = 0;
    std::unique_ptr<QTcpServer> m_Server;
    std::map<QTcpSocket*, QByteArray> m_Buffers;
    std::vector<RecordedRequest> m_Requests;
};

} // namespace motrack::library_service::testing
