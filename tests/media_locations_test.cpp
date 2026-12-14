#include "local_media_path.hpp"
#include "workspace_document.hpp"

#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QString>
#include <QTemporaryDir>
#include <gtest/gtest.h>

#include <stdexcept>
#include <string>
#include <vector>

/// How a project finds its linked media again after folders were moved, removed or restored, and what a `.motrack` file
/// in another folder then refers to. The project is linked-images.trk, which Tracker wrote, with its four different
/// pictures `images/frame0.png` to `images/frame3.png`. Expected references follow from the folders that each test makes.
namespace
{

constexpr int PICTURES = 4;

QString fixture(const QString& name)
{
    return QString::fromUtf8(MOTRACK_FIXTURES) + "/../corpus/fixtures/linked-images/" + name;
}

QString picture(int index)
{
    return QString("frame%1.png").arg(index);
}

QByteArray bytesOf(const QString& path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray{};
}

void makeFolder(const QString& path)
{
    if (!QDir().mkpath(path))
    {
        throw std::runtime_error("Could not create a test folder.");
    }
}

/// Copies the four pictures of the fixture into `folder`.
void copyPictures(const QString& folder)
{
    makeFolder(folder);
    for (int index = 0; index < PICTURES; ++index)
    {
        if (!QFile::copy(fixture("images/" + picture(index)), folder + '/' + picture(index)))
        {
            throw std::runtime_error("Could not copy a test picture.");
        }
    }
}

/// Writes the Tracker file with its pictures in `pictures` instead of `images/`, and imports it as the application does.
motrack::WorkspaceDocument importLinkedTo(const QString& path, const QByteArray& pictures)
{
    auto xml = bytesOf(fixture("linked-images.trk"));
    xml.replace("images/", pictures);
    {
        makeFolder(QFileInfo(path).path());
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly) || file.write(xml) != xml.size())
        {
            throw std::runtime_error("Could not write a test project.");
        }
    }
    auto document = motrack::importTrackerDocument(path);
    motrack::retainWorkspaceMediaLocations(document, path);
    return document;
}

/// Saves the project as `.motrack` at `destination` as the application does, and opens it again.
motrack::WorkspaceDocument savedAndOpened(motrack::WorkspaceDocument document, const QString& sourcePath, const QString& destination)
{
    motrack::rebaseWorkspaceMedia(document, sourcePath, destination);
    motrack::writeWorkspaceDocument(destination, document);
    return motrack::readWorkspaceDocument(destination);
}

/// What the project at `path` refers to: each picture as `prefix` and its name, with the content of the fixture.
void expectPictures(const motrack::WorkspaceDocument& document, const QString& path, const std::string& prefix)
{
    const auto& references = document.project.media().references;
    ASSERT_EQ(references.size(), static_cast<std::size_t>(PICTURES));
    for (int index = 0; index < PICTURES; ++index)
    {
        const auto& reference = references.at(static_cast<std::size_t>(index));
        EXPECT_EQ(reference, prefix + picture(index).toStdString());
        const auto content = bytesOf(motrack::resolveLocalMediaPath(path, reference));
        EXPECT_FALSE(content.isEmpty()) << reference;
        EXPECT_EQ(content, bytesOf(fixture("images/" + picture(index)))) << reference;
    }
}

TEST(MediaLocations, StayKnownWhenTheProjectFolderIsRemoved)
{
    const QTemporaryDir temporary;
    const auto input = temporary.filePath("import/input.trk");
    copyPictures(temporary.filePath("media"));
    const auto document = importLinkedTo(input, "../media/");
    ASSERT_EQ(document.mediaLocations.size(), PICTURES);
    ASSERT_TRUE(QFile::remove(input));
    ASSERT_TRUE(QDir(temporary.path()).rmdir("import"));

    const auto saved = temporary.filePath("exports/deep/saved.motrack");
    makeFolder(temporary.filePath("exports/deep"));
    expectPictures(savedAndOpened(document, input, saved), saved, "../../media/");
}

TEST(MediaLocations, FindMediaThatIsRestoredWhileTheProjectIsOpen)
{
    for (const bool folderRemoved : {false, true})
    {
        SCOPED_TRACE(folderRemoved ? "project folder removed" : "no location found at first");
        const QTemporaryDir temporary;
        const auto input = temporary.filePath("import/input.trk");
        makeFolder(temporary.filePath("media"));
        makeFolder(temporary.filePath("exports"));
        auto document = importLinkedTo(input, "../media/");
        if (!folderRemoved)
        {
            // As when a link could not be followed at the time, on every platform.
            for (auto& location : document.mediaLocations)
            {
                location.clear();
            }
        }
        // Media that is missing does not stop a save, and its references still follow the new folder.
        const auto missing = temporary.filePath("exports/missing.motrack");
        const auto references = savedAndOpened(document, input, missing).project.media().references;
        ASSERT_EQ(references.size(), static_cast<std::size_t>(PICTURES));
        EXPECT_EQ(references.front(), "../media/frame0.png");
        EXPECT_FALSE(QFileInfo::exists(motrack::resolveLocalMediaPath(missing, references.front())));

        copyPictures(temporary.filePath("media"));
        if (folderRemoved)
        {
            ASSERT_TRUE(QFile::remove(input));
            ASSERT_TRUE(QDir(temporary.path()).rmdir("import"));
        }
        const auto saved = temporary.filePath("exports/saved.motrack");
        expectPictures(savedAndOpened(document, input, saved), saved, "../media/");
        motrack::refreshWorkspaceMediaLocations(document, input);
        ASSERT_EQ(document.mediaLocations.size(), PICTURES);
        for (int index = 0; index < PICTURES; ++index)
        {
            EXPECT_EQ(document.mediaLocations.value("../media/" + picture(index)),
                      QFileInfo(temporary.filePath("media/" + picture(index))).canonicalFilePath());
        }
    }
}

TEST(MediaLocations, CompareWholeFolderNames)
{
    // OSP's XML.getPathRelativeTo takes Lab1 for a parent of Lab10, because the text of one path starts with the other
    // (osp#42, #265). So Tracker writes "0/images/..." for a project in Lab1 with its media in Lab10.
    const QTemporaryDir temporary;
    const auto project = temporary.filePath("Lab1");
    makeFolder(project);
    copyPictures(temporary.filePath("Lab10/images"));
    const auto input = temporary.filePath("Lab10/input.trk");
    const auto document = importLinkedTo(input, "images/");
    std::vector<QString> destinations{project + "/saved.motrack", project + "//doubled.motrack", project + "/./dotted.motrack"};
#ifdef _WIN32
    destinations.push_back(temporary.filePath("lab1") + "/folded.motrack"); // The same folder on Windows.
#endif
    for (const auto& destination : destinations)
    {
        SCOPED_TRACE(destination.toStdString());
        expectPictures(savedAndOpened(document, input, destination), destination, "../Lab10/images/");
    }
#ifdef _WIN32
    const auto beside = temporary.filePath("LAB10") + "/beside.motrack";
    expectPictures(savedAndOpened(document, input, beside), beside, "images/");

    // The same while the pictures are missing: they are found again when they are back.
    const auto images = temporary.filePath("Lab10/images");
    const auto away = temporary.filePath("away");
    ASSERT_TRUE(QDir().rename(images, away));
    const auto later = temporary.filePath("LAB10") + "/later.motrack";
    const auto missing = savedAndOpened(document, input, later);
    ASSERT_TRUE(QDir().rename(away, images));
    expectPictures(missing, later, "images/");
#endif

    // What Tracker then wrote names a missing file in Lab1. It must never lead to the file in Lab10.
    const auto wrong = motrack::resolveLocalMediaPath(project + "/saved.trk", "0/images/frame0.png");
    EXPECT_EQ(QDir::cleanPath(wrong), QDir::cleanPath(QFileInfo(project).canonicalFilePath() + "/0/images/frame0.png"));
    EXPECT_FALSE(QFileInfo::exists(wrong));
    // Without the folder of the project there is no place to start from.
    EXPECT_TRUE(motrack::resolveLocalMediaPath(temporary.filePath("missing/saved.trk"), "frame0.png").isEmpty());
}

#ifndef _WIN32
// QFile::link makes symbolic links here. On Windows it makes shortcuts, which are ordinary files.
TEST(MediaLocations, FollowALinkToAFolderThatIsRestoredLater)
{
    const QTemporaryDir temporary;
    const auto input = temporary.filePath("import/input.trk");
    const auto link = temporary.filePath("import/images");
    makeFolder(temporary.filePath("import"));
    makeFolder(temporary.filePath("exports"));
    ASSERT_TRUE(QFile::link(temporary.filePath("restored"), link));
    const auto document = importLinkedTo(input, "images/");
    ASSERT_TRUE(QFile::remove(input));
    ASSERT_TRUE(QFile::remove(link));
    ASSERT_TRUE(QDir(temporary.path()).rmdir("import"));
    copyPictures(temporary.filePath("restored"));

    const auto saved = temporary.filePath("exports/saved.motrack");
    expectPictures(savedAndOpened(document, input, saved), saved, "../restored/");
}

TEST(MediaLocations, FollowLinksBeforeTheParentFolder)
{
    // `source/shortcut` leads to `assets/deep`, so `shortcut/../images` is `assets/images`, as the system opens it, and
    // not `source/images`, as the text of the path says. Pictures with other content are in the wrong folder.
    const QTemporaryDir temporary;
    const auto source = temporary.filePath("source");
    const auto right = temporary.filePath("elsewhere/assets");
    copyPictures(right + "/images");
    makeFolder(right + "/deep");
    makeFolder(source + "/images");
    for (int index = 0; index < PICTURES; ++index)
    {
        ASSERT_TRUE(QFile::copy(fixture("images/" + picture((index + 1) % PICTURES)), source + "/images/" + picture(index)));
    }
    ASSERT_TRUE(QFile::link(right + "/deep", source + "/shortcut"));
    const auto exports = temporary.filePath("elsewhere/exports");
    makeFolder(exports);
    const auto exportsLink = temporary.filePath("exports-link");
    ASSERT_TRUE(QFile::link(exports, exportsLink));

    // The project itself is also opened through a link, and saved through one.
    const auto input = source + "/input.trk";
    static_cast<void>(importLinkedTo(input, "shortcut/../images/"));
    const auto inputLink = temporary.filePath("input-link.trk");
    ASSERT_TRUE(QFile::link(input, inputLink));
    auto document = motrack::importTrackerDocument(inputLink);
    motrack::retainWorkspaceMediaLocations(document, inputLink);
    const auto saved = exportsLink + "/saved.motrack";
    const auto opened = savedAndOpened(document, inputLink, saved);
    expectPictures(opened, saved, "../assets/images/");
    expectPictures(opened, exports + "/saved.motrack", "../assets/images/");
}
#endif

} // namespace
