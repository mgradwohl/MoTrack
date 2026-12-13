// motrack_library_service_tests: the Library Browser's services, which need a Qt event loop (docs/library-browser.md §9).

#include "app_locale.hpp"
#include "test_support.hpp"

#include <QCoreApplication>
#include <gtest/gtest.h>

int main(int argc, char** argv)
{
    const QCoreApplication application(argc, argv);
    motrack::configureProcessLocale();
    if (const auto arguments = QCoreApplication::arguments(); arguments.size() >= 3 && arguments.at(1).startsWith("--cache-"))
    {
        return motrack::library_service::testing::runCacheProcess(arguments);
    }
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
