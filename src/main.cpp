// SPDX-License-Identifier: GPL-2.0-or-later
// lulld: shared maintenance windows for background work while the system sleeps
#include "scheduler.h"

#include <QCoreApplication>

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    app.setApplicationName(QStringLiteral("lulld"));
    Scheduler scheduler(Config::load());
    if (!scheduler.start()) {
        return 1;
    }
    return app.exec();
}
