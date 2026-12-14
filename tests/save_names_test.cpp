// The names that the save dialogs offer (#407, #469).

#include "save_names.hpp"

#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <gtest/gtest.h>

namespace
{

class SaveNames : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        ASSERT_TRUE(m_Folder.isValid());
    }
    void create(const QStringList& names) const
    {
        for (const auto& name : names)
        {
            QFile file(QDir(m_Folder.path()).filePath(name));
            ASSERT_TRUE(file.open(QIODevice::WriteOnly)) << name.toStdString();
        }
    }
    /// The offered name without its folder.
    [[nodiscard]] QString offered(const QString& source, const QString& suffix = "motrack") const
    {
        const QDir folder(m_Folder.path());
        return folder.relativeFilePath(motrack::suggestedSavePath(folder.filePath(source), suffix));
    }

    QTemporaryDir m_Folder;
};

TEST_F(SaveNames, OffersTheNameOfTheOpenedFileInItsFolder)
{
    create({"Lab.trk", "Archive.v2.trz", "movie.mov"});
    EXPECT_EQ(offered("Lab.trk"), "Lab.motrack");
    EXPECT_EQ(offered("Archive.v2.trz"), "Archive.v2.motrack");
    EXPECT_EQ(offered("movie.mov"), "movie.motrack");
    EXPECT_EQ(motrack::suggestedSavePath({}, "motrack"), QString{});
}

TEST_F(SaveNames, NeverOffersAFileThatExistsOrTheNameOfAnotherProject)
{
    create({"Lab.trk", "Lab.motrack"});
    EXPECT_EQ(offered("Lab.trk"), "Lab (2).motrack");
    create({"Lab (2).motrack"});
    EXPECT_EQ(offered("Lab.trk"), "Lab (3).motrack");
    // Lab (3).motrack would look like the companion of this file.
    create({"Lab (3).trk"});
    EXPECT_EQ(offered("Lab.trk"), "Lab (4).motrack");
    create({"run.mov", "run.trk"});
    EXPECT_EQ(offered("run.mov"), "run (2).motrack");
}

TEST_F(SaveNames, ExtensionsCountInAnyLetterCase)
{
    create({"Lab.zip", "Lab.TRK", "Run.TRK", "Solo.Motrack", "Solo.trk"});
    EXPECT_EQ(offered("Lab.zip"), "Lab (2).motrack"); // Lab.motrack would look like the companion of Lab.TRK.
    EXPECT_EQ(offered("Run.TRK"), "Run.motrack");
    EXPECT_EQ(offered("Solo.trk"), "Solo (2).motrack");
}

TEST_F(SaveNames, ATrackerFileNeverGetsTheNameOfTheOpenedOne)
{
    create({"Lab.trk", "Pack.zip"});
    EXPECT_EQ(offered("Lab.trk", "trk"), "Lab (2).trk");
    EXPECT_EQ(offered("Pack.zip", "trz"), "Pack.trz");
    create({"Pack.trk"}); // #407, second point.
    EXPECT_EQ(offered("Pack.zip", "trz"), "Pack (2).trz");
}

TEST_F(SaveNames, KeepsPercentSignsInNames)
{
    create({"Lab 50%2.zip", "Lab 50%2.trz", "run%1.trk", "run%1.motrack"});
    EXPECT_EQ(offered("Lab 50%2.zip", "trz"), "Lab 50%2 (2).trz");
    EXPECT_EQ(offered("run%1.trk"), "run%1 (2).motrack");
}

TEST_F(SaveNames, OffersOnlyTheFolderIfEveryNumberIsTaken)
{
    QStringList names{"Lab.trk", "Lab.motrack"};
    for (int copy = 2; copy <= 999; ++copy)
        names.push_back(QString("Lab (%1).motrack").arg(copy));
    create(names);
    EXPECT_EQ(QDir::cleanPath(motrack::suggestedSavePath(m_Folder.filePath("Lab.trk"), "motrack")), QDir::cleanPath(m_Folder.path()));
}

} // namespace
