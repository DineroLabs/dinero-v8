// Offline artwork utility only. The wallet itself doesn't need QtSvg.
#include <QCoreApplication>
#include <QImage>
#include <QPainter>
#include <QSvgRenderer>

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    if (argc != 4) return 1;
    QSvgRenderer svg(QString::fromLocal8Bit(argv[1]));
    const int px = QString::fromLocal8Bit(argv[2]).toInt();
    if (!svg.isValid() || px < 16 || px > 1024) return 1;

    // Supersample directly from the vector, including at tray icon sizes.
    QImage canvas(px * 4, px * 4, QImage::Format_ARGB32_Premultiplied);
    canvas.fill(Qt::transparent);
    QPainter painter(&canvas);
    painter.setRenderHint(QPainter::Antialiasing);
    svg.render(&painter);
    painter.end();
    auto icon = canvas.scaled(px, px, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);

    // A clear background, two open slots, and a clear counter inside the D.
    const int y = px / 2;
    if (icon.pixelColor(0, 0).alpha() || icon.pixelColor(px * 60 / 100, y).alpha()
        || icon.pixelColor(px * 2 / 5, y).alpha() < 128
        || icon.pixelColor(px * 53 / 100, y).alpha() < 128
        || icon.pixelColor(px * 34 / 100, y).alpha() >= 128
        || icon.pixelColor(px * 46 / 100, y).alpha() >= 128) {
        qWarning("Dinero mark lost a stroke or a gap at %d px", px);
        return 1;
    }
    return icon.save(QString::fromLocal8Bit(argv[3])) ? 0 : 1;
}
