// SPDX-License-Identifier: GPL-2.0-or-later
// lulld: shared maintenance windows for background work while the system sleeps
#include "scheduler.h"

#include <QCoreApplication>
#include <QSocketNotifier>

#include <csignal>
#include <sys/socket.h>
#include <unistd.h>

namespace
{
int signalPipe[2] = {-1, -1};

void onSignal(int)
{
    const char byte = 1;
    [[maybe_unused]] const ssize_t written = write(signalPipe[0], &byte, 1);
}
}

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    app.setApplicationName(QStringLiteral("lulld"));
    Scheduler scheduler(Config::load());
    if (!scheduler.start()) {
        return 1;
    }
    // SIGTERM/SIGINT end the event loop, so that the service undoes what it changed (the Wi-Fi radio)
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, signalPipe) == 0) {
        auto *notifier = new QSocketNotifier(signalPipe[1], QSocketNotifier::Read, &app);
        QObject::connect(notifier, &QSocketNotifier::activated, &app, &QCoreApplication::quit);
        std::signal(SIGTERM, onSignal);
        std::signal(SIGINT, onSignal);
    }
    const int result = app.exec();
    scheduler.stop();
    return result;
}
