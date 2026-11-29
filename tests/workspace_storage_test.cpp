#include "workspace_storage.hpp"

#include "archive_group.hpp"
#include "reduced_documents.hpp"
#include "tracker_archive.hpp"
#include "workspace_document.hpp"

#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QTemporaryDir>
#include <QThread>
#include <gtest/gtest.h>

#include <exception>
#include <functional>
#include <memory>
#include <string>

namespace
{

/// Runs `work` on a thread that asks for a 512 KB stack, macOS's default for a worker and the smallest on a supported
/// platform. Windows ignores the request and gives the program's 1 MB (measured), so only macOS and Linux test 512 KB.
void onSmallStack(const std::function<void()>& work)
{
    std::exception_ptr failure;
    const std::unique_ptr<QThread> thread(QThread::create(
        [&]
        {
            try
            {
                work();
            }
            catch (...)
            {
                failure = std::current_exception();
            }
        }));
    thread->setStackSize(512U * 1024U);
    thread->start();
    thread->wait();
    if (failure)
    {
        std::rethrow_exception(failure);
    }
}

void put(const QString& path, const QByteArray& bytes)
{
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::WriteOnly));
    ASSERT_EQ(file.write(bytes), bytes.size());
}

/// The message `work` is refused with on a small stack; empty when it is not refused.
std::string refusal(const std::function<void()>& work)
{
    std::string message;
    onSmallStack(
        [&]
        {
            try
            {
                work();
            }
            catch (const motrack::ProjectError& error)
            {
                message = error.what();
            }
        });
    return message;
}

TEST(WorkspaceStorage, OpensTheDeepestJsonOnASmallStackAndRefusesDeeper)
{
    // Qt parses nested JSON recursively, which can overflow a worker's stack before Qt's own limit (#441).
    QTemporaryDir temporary;
    const auto path = temporary.filePath("deep.motrack");
    // An earlier version, whose reader ignores unknown keys. Version 7 refuses them; NativeDocument's test covers it.
    QFile file(QString::fromUtf8(MOTRACK_FIXTURES) + "/native/v5-plain.motrack");
    ASSERT_TRUE(file.open(QIODevice::ReadOnly));
    const auto saved = file.readAll();
    file.close();
    ASSERT_TRUE(saved.startsWith('{'));
    // A real project with a key that the reader ignores; the project itself is the outermost level.
    const auto withLevels = [&saved](int levels)
    {
        return "{\"ignored\":" + QByteArray(levels - 1, '[') + QByteArray(levels - 1, ']') + "," + saved.mid(1);
    };
    put(path, withLevels(motrack::MAX_WORKSPACE_JSON_DEPTH));
    EXPECT_EQ(refusal([&] { (void)motrack::readWorkspaceDocument(path); }), "");
    // Other checks would refuse some of these too, so the message shows that the depth check did, before Qt parsed.
    for (const int levels : {motrack::MAX_WORKSPACE_JSON_DEPTH + 1, 1'000, 1'000'000})
    {
        SCOPED_TRACE(levels);
        for (const auto& text : {withLevels(levels), QByteArray(levels, '['), QByteArray(levels, '[') + QByteArray(levels, ']')})
        {
            put(path, text);
            EXPECT_NE(refusal([&] { (void)motrack::readWorkspaceDocument(path); }).find("nested too deeply"), std::string::npos);
            EXPECT_NE(refusal([&] { (void)motrack::readArchiveGroup(path); }).find("nested too deeply"), std::string::npos);
        }
    }
}

TEST(WorkspaceStorage, CountsJsonDepthOutsideStrings)
{
    const QByteArray brackets(1'000, '[');
    // Brackets in strings and keys, after an escaped quote or an escaped backslash, are text.
    const auto text = motrack::parseWorkspaceJson(R"({"a":"\")" + brackets + R"(",")" + brackets + R"(":"\\","b":[1]})");
    EXPECT_EQ(text.value("a").toString(), "\"" + QString::fromLatin1(brackets));
    EXPECT_EQ(text.value(QString::fromLatin1(brackets)).toString(), "\\");
    EXPECT_EQ(text.value("b").toArray().size(), 1);
    // After a string that ends in an escaped backslash, they count again.
    EXPECT_THROW((void)motrack::parseWorkspaceJson(R"({"a":"\\","b":)" + brackets), motrack::ProjectError);
    // Siblings do not add depth, and text that is not an object gives nothing.
    QByteArray siblings = R"({"a":[)";
    for (int index = 0; index < 1'000; ++index)
    {
        siblings += "[],";
    }
    EXPECT_EQ(motrack::parseWorkspaceJson(siblings + "[]]}").value("a").toArray().size(), 1'001);
    EXPECT_TRUE(motrack::parseWorkspaceJson("[1]").isEmpty());
    EXPECT_TRUE(motrack::parseWorkspaceJson(R"({"a":)").isEmpty());
}

} // namespace
