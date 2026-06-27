/*
 * main.cpp - DouyinVideoDownload v1.1.4
 */
#include <QApplication>
#include <QStyleFactory>
#include "MainWindow.h"

int main(int argc, char* argv[]) {
    QApplication app(argc, argv);
    app.setStyle(QStyleFactory::create("Fusion"));
    app.setApplicationName("DouyinVideoDownload");
    app.setApplicationVersion("1.1.4");
    app.setOrganizationName("hyy-aaa");

    MainWindow w;
    w.show();
    return app.exec();
}
