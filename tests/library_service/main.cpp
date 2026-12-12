// motrack_library_service_tests: the Library Browser's services, which need a Qt event loop (docs/library-browser.md §9).

#include "app_locale.hpp"

#include <QCoreApplication>
#include <gtest/gtest.h>

int main(int argc, char** argv)
{
    const QCoreApplication application(argc, argv);
    motrack::configureProcessLocale();
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
