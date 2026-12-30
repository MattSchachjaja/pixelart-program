#include "tools.h"
#include "document.h"
#include "colorstate.h"
#include "history.h"
#include "commands.h"
#include "mirror.h"

#include <QPainter>
#include <QPen>
#include <QBrush>
#include <QColor>
#include <QImage>
#include <QRect>
#include <QPoint>
#include <QPolygonF>
#include <QPainterPath>
#include <QRadialGradient>
#include <QQueue>
#include <QVector>
#include <QFont>
#include <QFontMetrics>
#include <QKeyEvent>
#include <cmath>
#include <algorithm>

// =========================================================================
// Hilfsfunktionen
// =========================================================================

// Skaliert ein Bild pixelgenau (Nearest Neighbour). Pixel und Auswahlmaske
// werden mit derselben Abbildung skaliert und passen daher immer exakt
// zusammen – ohne weichgezeichnete, halbtransparente Raender.
template <typename Px>
static QImage scaleNearestT(const QImage& src, const QSize& size) {
    QImage dst(size, src.format());
    for (int y = 0; y < size.height(); ++y) {
        const int sy = int((2LL * y + 1) * src.height() / (2LL * size.height()));
        const Px* s = reinterpret_cast<const Px*>(src.constScanLine(sy));
        Px* d = reinterpret_cast<Px*>(dst.scanLine(y));
        for (int x = 0; x < size.width(); ++x)
            d[x] = s[(2LL * x + 1) * src.width() / (2LL * size.width())];
    }
    return dst;
}

static QImage scaleNearest(const QImage& src, const QSize& size) {
    if (src.isNull() || size.isEmpty()) return QImage();
    return src.depth() == 8 ? scaleNearestT<uchar>(src, size)
                            : scaleNearestT<QRgb>(src, size);
}

// Pixel, in dem eine Dokumentposition liegt.
static inline QPoint pixelAt(const QPointF& docPos) {
    return QPoint(int(std::floor(docPos.x())), int(std::floor(docPos.y())));
}

// Rechteck, das BEIDE Eckpixel enthaelt – egal in welche Richtung gezogen wird.
static inline QRect pixelRect(const QPoint& a, const QPoint& b) {
    return QRect(QPoint(qMin(a.x(), b.x()), qMin(a.y(), b.y())),
                 QPoint(qMax(a.x(), b.x()), qMax(a.y(), b.y())));
}

// Bresenham-Linie: ruft fn(x, y) fuer jeden Pixel inkl. Start und Ende auf.
template <typename Fn>
static void bresenham(QPoint a, const QPoint& b, Fn fn) {
    const int dx =  std::abs(b.x() - a.x());
    const int dy = -std::abs(b.y() - a.y());
    const int sx = a.x() < b.x() ? 1 : -1;
    const int sy = a.y() < b.y() ? 1 : -1;
    int err = dx + dy;
    for (;;) {
        fn(a.x(), a.y());
        if (a == b) break;
        const int e2 = 2 * err;
        if (e2 >= dy) { err += dy; a.rx() += sx; }
        if (e2 <= dx) { err += dx; a.ry() += sy; }
    }
}

// Pixelgenaue Ellipse bzw. Dreieck der Groesse w x h: erster Pixel der
// Zeile y. Beide Formen sind symmetrisch, der letzte Pixel ist w - 1 - left.
// Die Form fuellt das Rechteck immer bis an alle vier Kanten aus.
static int ellipseLeft(int w, int h, int y) {
    if (y == h / 2 || y == (h - 1) / 2) return 0;
    const double t = ((y + 0.5) - h / 2.0) / (h / 2.0);
    const double half = qMax(0.5, w / 2.0 * std::sqrt(qMax(0.0, 1.0 - t * t)));
    return qMax(0, int(std::ceil(w / 2.0 - half - 0.5)));
}
static int triangleLeft(int w, int h, int y) {
    if (h <= 1) return 0;
    const double half = 0.5 + (w / 2.0 - 0.5) * y / (h - 1);
    return qMax(0, int(std::ceil(w / 2.0 - half - 0.5)));
}

// Legt eine (premultiplied) Farbe über einen vorhandenen Pixel (SourceOver).
// So ÜBERZEICHNET eine halbtransparente Farbe die Pixel darunter, statt sie
// zu ersetzen. Bei voller Deckkraft ergibt das genau die Farbe selbst.
static inline QRgb blendOver(QRgb src, QRgb dst) {
    const int inv = 255 - qAlpha(src);
    if (inv == 0) return src;
    auto ch = [inv](int s, int d) { return qMin(255, s + (d * inv + 127) / 255); };
    return qRgba(ch(qRed(src),   qRed(dst)),
                 ch(qGreen(src), qGreen(dst)),
                 ch(qBlue(src),  qBlue(dst)),
                 ch(qAlpha(src), qAlpha(dst)));
}

static QImage polygonToMask(const QPolygonF& poly, int w, int h) {
    QImage mask(w, h, QImage::Format_Alpha8);
    mask.fill(0);
    if (poly.size() < 3) return mask;
    QPainterPath path;
    path.setFillRule(Qt::WindingFill);   // Schleifen im Lasso reissen kein Loch
    path.addPolygon(poly);
    QPainter painter(&mask);
    painter.setRenderHint(QPainter::Antialiasing, false);
    painter.setPen(Qt::NoPen);
    painter.setBrush(QBrush(Qt::white, Qt::SolidPattern));
    painter.drawPath(path);
    painter.end();
    return mask.convertToFormat(QImage::Format_Alpha8);
}

static QImage floodFillMask(const QImage& src, QPoint start, int tolerance) {
    QImage mask(src.size(), QImage::Format_Alpha8);
    mask.fill(0);
    if (src.isNull() || src.depth() < 32) return mask;
    if (start.x() < 0 || start.x() >= src.width() || start.y() < 0 || start.y() >= src.height())
        return mask;
    const int w = src.width(), h = src.height();
    // Direkter Byte-Zugriff statt pixel()/pixelIndex()/setPixel() – sicher und schnell.
    const QRgb target = reinterpret_cast<const QRgb*>(src.scanLine(start.y()))[start.x()];
    const int mbpl = mask.bytesPerLine();
    uchar* mbits = mask.bits();
    auto isSimilar = [&](QRgb a, QRgb b) {
        int dr = qAbs(qRed(a) - qRed(b));
        int dg = qAbs(qGreen(a) - qGreen(b));
        int db = qAbs(qBlue(a) - qBlue(b));
        int da = qAbs(qAlpha(a) - qAlpha(b));
        return (dr + dg + db + da) <= tolerance;
    };
    QQueue<QPoint> queue;
    queue.enqueue(start);
    mbits[start.y() * mbpl + start.x()] = 255;
    while (!queue.isEmpty()) {
        QPoint p = queue.dequeue();
        int x = p.x(), y = p.y();
        const int dx[] = {0, 0, 1, -1};
        const int dy[] = {1, -1, 0, 0};
        for (int i = 0; i < 4; ++i) {
            int nx = x + dx[i];
            int ny = y + dy[i];
            if (nx < 0 || nx >= w || ny < 0 || ny >= h) continue;
            if (mbits[ny * mbpl + nx] != 0) continue;
            const QRgb c = reinterpret_cast<const QRgb*>(src.scanLine(ny))[nx];
            if (isSimilar(c, target)) {
                mbits[ny * mbpl + nx] = 255;
                queue.enqueue(QPoint(nx, ny));
            }
        }
    }
    return mask;
}

// Alle Pixel des Bildes, die zur Zielfarbe ähnlich sind (Modus „alle Pixel“).
static QImage globalMatchMask(const QImage& src, QRgb target, int tolerance) {
    QImage mask(src.size(), QImage::Format_Alpha8);
    mask.fill(0);
    if (src.isNull() || src.depth() < 32) return mask;
    const int w = src.width(), h = src.height();
    const int mbpl = mask.bytesPerLine();
    uchar* mbits = mask.bits();
    auto isSimilar = [&](QRgb a, QRgb b) {
        int dr = qAbs(qRed(a) - qRed(b));
        int dg = qAbs(qGreen(a) - qGreen(b));
        int db = qAbs(qBlue(a) - qBlue(b));
        int da = qAbs(qAlpha(a) - qAlpha(b));
        return (dr + dg + db + da) <= tolerance;
    };
    for (int y = 0; y < h; ++y) {
        const QRgb* srow = reinterpret_cast<const QRgb*>(src.scanLine(y));
        uchar* mrow = mbits + y * mbpl;
        for (int x = 0; x < w; ++x)
            if (isSimilar(srow[x], target))
                mrow[x] = 255;
    }
    return mask;
}

// =========================================================================
// PencilTool
// =========================================================================

PencilTool::PencilTool(Document* doc, ColorState* cs, History* hist)
    : m_doc(doc), m_colors(cs), m_history(hist) {}

// Setzt einen einzelnen Pixel (premultiplied), respektiert Auswahl und –
// im Pixel-Perfekt-Modus – die Besuchs-Maske (keine Doppelpixel).
// Gespiegelte Pixelpositionen (ohne Duplikate, ohne das Original).
static QVector<QPoint> mirroredPixels(const Document* doc, int x, int y) {
    QVector<QPoint> out;
    auto& m = MirrorSettings::instance();
    if (!m.any()) return out;
    const int ax2 = qRound(m.axisX(doc->width())  * 2.0);
    const int ay2 = qRound(m.axisY(doc->height()) * 2.0);
    for (const auto& v : m.variants()) {
        const QPoint p(v.first ? ax2 - 1 - x : x, v.second ? ay2 - 1 - y : y);
        if (p != QPoint(x, y) && !out.contains(p)) out.append(p);
    }
    return out;
}

bool PencilTool::plot(int x, int y) {
    const bool fresh = plotOne(x, y);
    for (const QPoint& p : mirroredPixels(m_doc, x, y)) plotOne(p.x(), p.y());
    return fresh;
}

// Rueckgabe: true, wenn der Pixel in diesem Strich neu dazugekommen ist.
bool PencilTool::plotOne(int x, int y) {
    const int w = m_doc->width(), h = m_doc->height();
    if (x < 0 || x >= w || y < 0 || y >= h) return false;
    if (m_hasSel) {
        const uchar* sb = m_selMask.constBits();
        if (sb[y * m_selMask.bytesPerLine() + x] == 0) return false;
    }
    if (m_visited.testBit(y * w + x)) return false;
    m_visited.setBit(y * w + x);

    // Immer vom Pixel-Zustand VOR dem Strich ausgehen: halbtransparente
    // Farben überzeichnen (statt zu ersetzen), und ein Pixel, der im
    // selben Strich mehrfach getroffen wird, wird nicht immer dunkler
    // bzw. beim Löschen nicht immer durchsichtiger.
    const QRgb under = reinterpret_cast<const QRgb*>(m_beforeFull.constBits())
        [y * (m_beforeFull.bytesPerLine() / 4) + x];
    QRgb result;
    if (m_erasing) {
        // Premultiplied: alle Kanäle skalieren. Volle Stärke -> transparent.
        const float keep = 1.0f - m_eraseStrength;
        result = qRgba(qRound(qRed(under)  * keep), qRound(qGreen(under) * keep),
                       qRound(qBlue(under) * keep), qRound(qAlpha(under) * keep));
    } else {
        result = blendOver(m_penColor, under);
    }
    QImage& img = m_lay->image;
    reinterpret_cast<QRgb*>(img.bits())[y * (img.bytesPerLine() / 4) + x] = result;
    growDirty(QRect(x, y, 1, 1));
    return true;
}

// Holt einen Pixel aus dem Vor-Strich-Zustand zurück (zum Entfernen einer Ecke).
void PencilTool::restore(int x, int y) {
    restoreOne(x, y);
    for (const QPoint& p : mirroredPixels(m_doc, x, y)) restoreOne(p.x(), p.y());
}

void PencilTool::restoreOne(int x, int y) {
    const int w = m_doc->width(), h = m_doc->height();
    if (x < 0 || x >= w || y < 0 || y >= h) return;
    QImage& img = m_lay->image;
    QRgb* dbits = reinterpret_cast<QRgb*>(img.bits());
    const QRgb* sbits = reinterpret_cast<const QRgb*>(m_beforeFull.constBits());
    dbits[y * (img.bytesPerLine() / 4) + x] =
        sbits[y * (m_beforeFull.bytesPerLine() / 4) + x];
    m_visited.clearBit(y * w + x);
}

// Ein Schritt des Strichs auf den Nachbarpixel (x, y).
// Pixel-Perfekt: prev . last . new bilden eine L-Ecke, wenn prev und new
// diagonal benachbart sind und last der gemeinsame Knick ist. Dann wird last
// entfernt -> saubere Diagonale. Geprüft wird JEDER Pixel des Weges, also
// auch bei schnellen Bewegungen mit großen Sprüngen zwischen den Events.
void PencilTool::step(int x, int y) {
    const QPoint n(x, y);
    if (n == m_lastPx) return;
    if (m_pixelPerfect && m_prevPx != m_lastPx
        && qAbs(m_prevPx.x() - x) == 1 && qAbs(m_prevPx.y() - y) == 1
        && (m_lastPx == QPoint(m_prevPx.x(), y) || m_lastPx == QPoint(x, m_prevPx.y()))) {
        // Nur entfernen, wenn der Knick erst mit diesem Schritt entstand –
        // sonst risse eine Kreuzung ein Loch in den schon gezogenen Strich.
        if (m_lastFresh) restore(m_lastPx.x(), m_lastPx.y());
        m_lastPx = m_prevPx;
    }
    m_lastFresh = plot(x, y);
    m_prevPx = m_lastPx;
    m_lastPx = n;
}

bool PencilTool::mousePress(const QPointF& docPos, Qt::MouseButton button, Qt::KeyboardModifiers) {
    if (button != Qt::LeftButton && button != Qt::RightButton) return false;
    m_lay = m_doc->activeLayer();
    if (!m_lay) return false;
    if (m_lay->locked) return false;  // Ebene gesperrt: nicht zeichnen

    const QPoint px = pixelAt(docPos);   // darf auch neben der Leinwand liegen

    m_drawing = true;
    m_erasing = (button == Qt::RightButton);
    m_dirtyRect = QRect();
    m_beforeFull = m_lay->image.copy();
    m_hasSel = m_doc->hasSelection();
    m_selMask = m_hasSel ? m_doc->selectionMask() : QImage();
    m_visited = QBitArray(m_doc->width() * m_doc->height());

    // premultiplied Stiftfarbe (Radieren = transparent).
    QColor c = m_colors->activeColor();
    const int a = c.alpha();
    // Löschstärke aus dem Alpha der aktiven Farbe ableiten: alpha=255
    // bedeutet vollständiges Löschen, alpha=0 bedeutet kein Löschen.
    m_eraseStrength = (m_erasing ? (a / 255.0f) : 1.0f);
    m_penColor = m_erasing ? qRgba(0, 0, 0, 0)
                           : qRgba(c.red() * a / 255, c.green() * a / 255,
                                   c.blue() * a / 255, a);

    m_lastPx = m_prevPx = px;
    m_lastFresh = plot(px.x(), px.y());

    emit m_doc->changed();
    return true;
}

void PencilTool::mouseMove(const QPointF& docPos, Qt::KeyboardModifiers) {
    if (!m_drawing) return;
    // Nicht auf den Rand begrenzen: außerhalb der Leinwand wird einfach
    // nichts gesetzt (sonst zöge der Stift eine Linie am Rand entlang).
    const QPoint n = pixelAt(docPos);
    if (n == m_lastPx) return;
    bresenham(m_lastPx, n, [this](int x, int y) { step(x, y); });
    emit m_doc->changed();
}

void PencilTool::mouseRelease(const QPointF&, Qt::MouseButton button) {
    if (button != Qt::LeftButton && button != Qt::RightButton) return;
    if (!m_drawing) return;
    m_drawing = false;

    QRect docBounds(0, 0, m_doc->width(), m_doc->height());
    QRect r = m_dirtyRect.intersected(docBounds);
    if (!r.isEmpty()) {
        r = r.adjusted(-2, -2, 2, 2).intersected(docBounds);
        QImage after  = m_lay->image.copy(r);
        QImage before = m_beforeFull.copy(r);
        m_history->push(new StrokeCommand(m_doc, m_doc->activeLayerIndex(), r, before, after,
                                          m_erasing ? "Radieren" : "Bleistiftstrich"));
    }
    m_dirtyRect = QRect();
}

void PencilTool::growDirty(const QRect& r) {
    if (m_dirtyRect.isNull()) m_dirtyRect = r;
    else m_dirtyRect = m_dirtyRect.united(r);
}

// =========================================================================
// BrushTool
// =========================================================================

BrushTool::BrushTool(Document* doc, ColorState* cs, History* hist)
    : m_doc(doc), m_colors(cs), m_history(hist) {}

bool BrushTool::mousePress(const QPointF& docPos, Qt::MouseButton button, Qt::KeyboardModifiers) {
    if (button != Qt::LeftButton && button != Qt::RightButton) return false;
    if (!m_doc->activeLayer()) return false;
    if (m_doc->activeLayer()->locked) return false;  // Ebene gesperrt
    m_drawing = true;
    m_erasing = (button == Qt::RightButton);
    m_last = docPos;
    m_dirtyRect = QRect();
    m_beforeFull = m_doc->activeLayer()->image.copy();
    // Max-Maske für diesen Strich: komplett leer, wächst nur durch Maximum.
    m_strokeMask = QImage(m_doc->width(), m_doc->height(), QImage::Format_Alpha8);
    m_strokeMask.fill(0);
    paintDot(docPos, m_erasing);
    emit m_doc->changed();
    return true;
}

void BrushTool::mouseMove(const QPointF& docPos, Qt::KeyboardModifiers) {
    if (!m_drawing) return;
    paintLine(m_last, docPos, m_erasing);
    m_last = docPos;
    emit m_doc->changed();
}

void BrushTool::mouseRelease(const QPointF&, Qt::MouseButton button) {
    if (button != Qt::LeftButton && button != Qt::RightButton) return;
    if (!m_drawing) return;
    m_drawing = false;
    QRect docBounds(0, 0, m_doc->width(), m_doc->height());
    QRect r = m_dirtyRect.intersected(docBounds);
    if (r.isEmpty()) return;
    r = r.adjusted(-m_size, -m_size, m_size, m_size).intersected(docBounds);
    QImage after = m_doc->activeLayer()->image.copy(r);
    QImage before = m_beforeFull.copy(r);
    m_history->push(new StrokeCommand(m_doc, m_doc->activeLayerIndex(), r, before, after,
                                      m_erasing ? "Radieren" : "Pinselstrich"));
}

// Immer Max-Maske: Strich stapelt sich nie auf.
void BrushTool::paintDot(const QPointF& p, bool erase) {
    stampDab(p, erase);
}
//     (m_strokeMask), NICHT aufaddiert. So bleibt ein Strich überall so
//     weich wie ein einzelner Stempel – überlappende Stempel beim Halten
//     stapeln sich nicht auf.
//
// --- Max-Maske: Alpha-Werte werden über ein Maximum geführt
//     (m_strokeMask), NICHT aufaddiert. Strich stapelt sich nie.
//
// Dither-Modus: nur harte Pixel (Alpha 0 oder 255). Weichheit steuert die
//   Dither-Intensität:
//     Weichheit 0   → kein Dither, volle Pinselfüllung
//     Weichheit 100 → reiner Dither, Pixel haben Abstand voneinander
//
// Pro Pixel:
//   dabA        = Stempel-Deckkraft an dieser Stelle (Gamma-Kurve)
//   maskPixel   = max(bisheriger Wert, dabA)    <- keine Stapelung!
//   sichtbar    = Originalpixel + Pinselfarbe @ maskPixel
void BrushTool::stampDab(const QPointF& pos, bool erase) {
    // Harte Pinsel rasten im Pixelraster ein: ungerade Größe -> Pixelmitte,
    // gerade Größe -> Pixelecke. So ist jeder Stempel exakt m_size Pixel groß
    // und sitzt genau unter der Maus (Größe 1 trifft immer genau 1 Pixel).
    QPointF p = pos;
    if (isHard()) {
        if (m_size % 2) p = QPointF(pixelAt(pos)) + QPointF(0.5, 0.5);
        else            p = QPointF(std::round(pos.x()), std::round(pos.y()));
    }
    stampDabOne(p, erase);
    auto& m = MirrorSettings::instance();
    if (!m.any()) return;
    const double ax2 = m.axisX(m_doc->width())  * 2.0;
    const double ay2 = m.axisY(m_doc->height()) * 2.0;
    QVector<QPointF> done{p};
    for (const auto& v : m.variants()) {
        const QPointF q(v.first ? ax2 - p.x() : p.x(),
                        v.second ? ay2 - p.y() : p.y());
        if (!done.contains(q)) { done.append(q); stampDabOne(q, erase); }
    }
}

void BrushTool::stampDabOne(const QPointF& p, bool erase) {
    Layer* lay = m_doc->activeLayer();
    if (!lay || m_strokeMask.isNull()) return;

    const int docW = m_doc->width();
    const int docH = m_doc->height();
    const qreal cx = p.x();
    const qreal cy = p.y();
    const qreal radius = m_size / 2.0;

    const int x0 = qMax(0, int(std::floor(cx - radius)) - 1);
    const int y0 = qMax(0, int(std::floor(cy - radius)) - 1);
    const int x1 = qMin(docW - 1, int(std::ceil(cx + radius)) + 1);
    const int y1 = qMin(docH - 1, int(std::ceil(cy + radius)) + 1);
    if (x0 > x1 || y0 > y1) return;

    // Beim Löschen steuert das Alpha der aktiven Farbe die Löschstärke
    // (voller Alpha = vollständiges Löschen). Daher für Löschen nicht
    // auf 255 erzwingen, sondern das aktive Alpha verwenden.
    const QColor active = m_colors->activeColor();
    const QColor col    = erase ? QColor(0, 0, 0, active.alpha()) : active;
    const int bR = col.red(), bG = col.green(), bB = col.blue(), bA = col.alpha();

    // Weichheit 0   = komplett hart (Sprungfunktion, alle Pixel voll)
    // Weichheit > 0 = Gammakurve, Gamma steigt mit der Weichheit (tieferer Übergang)
    const bool  hard  = isHard();
    const qreal gamma = hard ? 0.0 : (0.5 + (m_softness / 100.0) * 3.0);
    const qreal invR  = (radius > 0.0) ? 1.0 / radius : 0.0;
    const qreal r2    = radius * radius;

    // Dither-Vorbereitung: Schwellenwert skaliert mit Weichheit
    // ditherFactor: 0.0 bei Weichheit=0 (kein Dither), 1.0 bei Weichheit=100 (reiner Dither)
    const qreal ditherFactor = m_softness / 100.0;

    QImage& layerImg = lay->image;
    const int layerBpl  = layerImg.bytesPerLine();
    const int beforeBpl = m_beforeFull.bytesPerLine();
    const int maskBpl   = m_strokeMask.bytesPerLine();

    // Auswahlmaske holen (falls vorhanden), um nur in ausgewählten Pixeln zu malen.
    const bool  hasSel  = m_doc->hasSelection();
    const QImage selMask = hasSel ? m_doc->selectionMask() : QImage();
    const uchar* selBits = hasSel ? selMask.constBits() : nullptr;
    const int   selBpl   = hasSel ? selMask.bytesPerLine() : 0;

    for (int y = y0; y <= y1; ++y) {
        const qreal dy = (y + 0.5) - cy;    // Abstand zur Pixelmitte
        QRgb*       layerRow  = reinterpret_cast<QRgb*>(layerImg.bits() + y * layerBpl);
        const QRgb* beforeRow = reinterpret_cast<const QRgb*>(m_beforeFull.constBits() + y * beforeBpl);
        uchar*      maskRow   = m_strokeMask.bits() + y * maskBpl;
        const uchar* selRow   = selBits ? (selBits + y * selBpl) : nullptr;

        for (int x = x0; x <= x1; ++x) {
            // Nur in ausgewählten Pixeln zeichnen.
            if (selRow && selRow[x] == 0) continue;

            const qreal dx = (x + 0.5) - cx;

            // Stempel-Alpha an diesem Pixel bestimmen.
            int dabA;
            if (hard) {
                dabA = (dx * dx + dy * dy <= r2) ? 255 : 0;
            } else {
                const qreal dist = std::sqrt(dx * dx + dy * dy);
                if (dist >= radius) continue;
                const qreal t = dist * invR;                 // 0..1
                dabA = int(std::pow(1.0 - t, gamma) * 255.0);
            }
            if (dabA <= 0) continue;

            // Dither: mathematisch perfektes, versetztes Schachbrettmuster.
            // Nur harte Pixel. Weichheit steuert die Dither-Intensität:
            //   "helle" Felder ((x+y) gerade) haben niedrigere Schwelle → eher gezeichnet
            //   "dunkle" Felder ((x+y) ungerade) haben höhere Schwelle → eher übersprungen
            //   Weichheit 0   → helle immer, dunkle ab 50% → kaum sichtbares Dither
            //   Weichheit 100 → helle ab 50%, dunkle nie → reines Schachbrett mit Lücken
            if (m_dither) {
                const bool light = ((x + y) & 1) == 0;
                const qreal intensity = dabA / 255.0;
                const qreal threshold = light
                    ? (0.5 * ditherFactor)       // 0.0 .. 0.5
                    : (0.5 + 0.5 * ditherFactor); // 0.5 .. 1.0
                dabA = (intensity > threshold) ? 255 : 0;
            }
            if (dabA <= 0) continue;

            // --- Max-Logik: nur aktualisieren, wenn dieser Stempel
            //     opaker ist als alles Bisherige. Keine Stapelung! ---
            uchar& m = maskRow[x];
            if (dabA <= m) continue;
            m = static_cast<uchar>(dabA);

            // --- Pixel neu berechnen: Original + Farbe @ Masken-Alpha ---
            const QRgb before = beforeRow[x];
            const int  dA     = qAlpha(before);          // Original-Alpha
            const int  effA   = (dabA * bA) / 255;        // effektive Quelle
            const int  invA   = 255 - effA;

            int rA, rR, rG, rB;
            if (erase) {
                // DestinationOut: herausnehmen.
                rA = (dA * invA) / 255;
                rR = (qRed(before)   * invA) / 255;
                rG = (qGreen(before) * invA) / 255;
                rB = (qBlue(before)  * invA) / 255;
            } else {
                // SourceOver (premultiplied): Farbe darüberlegen.
                rA = effA + (dA * invA) / 255;
                rR = (bR * effA) / 255 + (qRed(before)   * invA) / 255;
                rG = (bG * effA) / 255 + (qGreen(before) * invA) / 255;
                rB = (bB * effA) / 255 + (qBlue(before)  * invA) / 255;
            }
            layerRow[x] = qRgba(rR, rG, rB, rA);
        }
    }

    growDirty(QRect(x0, y0, x1 - x0 + 1, y1 - y0 + 1));
}

// Interpoliert zwischen zwei Punkten. Der Stempelabstand hängt von der
// Weichheit ab, damit der Strich auch bei sehr weichen Pinseln und
// schnellem Ziehen lückenlos durchzieht:
//   - hart:           volle Scheiben überlappen stark → größerer Abstand ok
//   - weich (hohes Gamma): sichtbarer Kern ist klein → sehr enger Abstand
void BrushTool::paintLine(const QPointF& a, const QPointF& b, bool erase) {
    const qreal dist = std::hypot(b.x() - a.x(), b.y() - a.y());
    if (dist <= 0.0) return;

    const qreal radius = m_size / 2.0;
    qreal spacing;
    if (isHard()) {
        spacing = qMax(1.0, radius * 0.4);                 // hart: 0,2 × Größe
    } else {
        const qreal gamma = 0.5 + (m_softness / 100.0) * 3.0;
        spacing = qMax(0.5, radius / (3.0 + 4.0 * gamma)); // weich: sehr eng
    }

    const int steps = int(dist / spacing) + 1;
    // Bei i=1 beginnen, damit der Startpunkt (bereits gestempelt) nicht
    // doppelt gezeichnet wird.
    for (int i = 1; i <= steps; ++i) {
        const qreal t = qreal(i) / steps;
        paintDot(a + (b - a) * t, erase);
    }
}

void BrushTool::growDirty(const QRect& r) {
    if (m_dirtyRect.isNull()) m_dirtyRect = r;
    else m_dirtyRect = m_dirtyRect.united(r);
}

// =========================================================================
// RectSelectTool
// =========================================================================

RectSelectTool::RectSelectTool(Document* doc) : m_doc(doc) {}

bool RectSelectTool::mousePress(const QPointF& docPos, Qt::MouseButton button, Qt::KeyboardModifiers mods) {
    // Rechte Maustaste = Subtraktionsmodus (Auswahl aufheben).
    if (button == Qt::RightButton) {
        button = Qt::LeftButton;
        mods |= Qt::AltModifier;   // als Merkmal für Subtraktion nutzen
    }
    if (button != Qt::LeftButton) return false;

    m_dragging = true;
    m_addMode = bool(mods & Qt::ControlModifier);   // STRG = vereinigen
    m_subMode = bool(mods & Qt::AltModifier);        // ALT / Rechtsklick = subtrahieren
    QPointF snapped(std::floor(docPos.x()), std::floor(docPos.y()));

    if (m_mode == Lasso) {
        m_points.clear();
        m_points.push_back(snapped);
        m_lastPoint = snapped;
    } else {
        m_start = m_end = snapped;
    }
    return true;
}

void RectSelectTool::mouseMove(const QPointF& docPos, Qt::KeyboardModifiers) {
    if (!m_dragging) return;
    QPointF snapped(std::floor(docPos.x()), std::floor(docPos.y()));
    if (m_mode == Lasso) {
        if (snapped != m_lastPoint) {
            m_points.push_back(snapped);
            m_lastPoint = snapped;
            emit m_doc->changed();
        }
    } else {
        m_end = snapped;
        emit m_doc->changed();
    }
}

void RectSelectTool::mouseRelease(const QPointF& docPos, Qt::MouseButton button) {
    // Sowohl Links- als auch Rechtsklick beenden den Ziehvorgang
    // (Rechtsklick = Subtraktion, in mousePress als m_subMode markiert).
    if (button != Qt::LeftButton && button != Qt::RightButton) return;
    if (!m_dragging) return;
    m_dragging = false;

    // Pixelgenau: die Loslass-Position ist der verbindliche Endpunkt
    // (nicht die letzte Move-Position, die minimal abweichen kann).
    const QPointF snapped(std::floor(docPos.x()), std::floor(docPos.y()));
    if (m_mode == Lasso) {
        if (snapped != m_lastPoint) m_points.push_back(snapped);
        finishLasso();
        return;
    }
    m_end = snapped;

    // Rechteck / Ellipse: pixelgenaue Maske im normalize+geschnittenen Rechteck.
    // Start- UND Endpixel gehören immer zur Auswahl, in jeder Ziehrichtung.
    const QRect drawn = pixelRect(m_start.toPoint(), m_end.toPoint());
    const QRect r = drawn.intersected(QRect(0, 0, m_doc->width(), m_doc->height()));

    if (r.isEmpty()) {
        if (!m_addMode && !m_subMode) m_doc->clearSelection();
        return;
    }

    QImage mask(m_doc->width(), m_doc->height(), QImage::Format_Alpha8);
    mask.fill(0);
    const int bpl = mask.bytesPerLine();
    uchar* bits = mask.bits();

    if (m_mode == Ellipse) {
        // Pixelgenaue Ellipse im VOLLEN aufgezogenen Rechteck (auch wenn es
        // über die Leinwand hinausragt), erst danach auf r beschnitten.
        for (int y = r.top(); y <= r.bottom(); ++y) {
            const int left = ellipseLeft(drawn.width(), drawn.height(), y - drawn.top());
            const int x0 = qMax(r.left(),  drawn.left()  + left);
            const int x1 = qMin(r.right(), drawn.right() - left);
            for (int x = x0; x <= x1; ++x)
                bits[y * bpl + x] = 255;
        }
    } else {
        // Rechteck
        for (int y = r.top(); y <= r.bottom(); ++y)
            for (int x = r.left(); x <= r.right(); ++x)
                bits[y * bpl + x] = 255;
    }

    if (m_subMode)      m_doc->subtractFromSelection(mask);
    else if (m_addMode) m_doc->addToSelection(mask);
    else                m_doc->setSelection(mask);
}

void RectSelectTool::finishLasso() {
    if (m_points.size() < 3) {
        if (!m_addMode && !m_subMode) m_doc->clearSelection();
        emit m_doc->selectionChanged();
        emit m_doc->changed();
        return;
    }
    // Fläche zwischen den Pixel-MITTEN füllen und die umfahrenen Pixel selbst
    // dazunehmen – so gehört jeder Pixel unter der gezogenen Linie auf allen
    // Seiten zur Auswahl (vorher fehlten rechts und unten je 1 Pixel).
    QPolygonF poly = m_points;
    if (poly.first() != poly.last()) poly.push_back(poly.first());
    const int w = m_doc->width(), h = m_doc->height();
    QImage mask = polygonToMask(poly.translated(0.5, 0.5), w, h);
    for (int i = 1; i < poly.size(); ++i)
        bresenham(poly[i - 1].toPoint(), poly[i].toPoint(), [&](int x, int y) {
            if (x >= 0 && x < w && y >= 0 && y < h) mask.scanLine(y)[x] = 255;
        });
    if (m_subMode)      m_doc->subtractFromSelection(mask);
    else if (m_addMode) m_doc->addToSelection(mask);
    else                m_doc->setSelection(mask);
}

void RectSelectTool::finish() {
    if (!m_dragging) return;
    m_dragging = false;
    m_points.clear();
    emit m_doc->changed();
}

void RectSelectTool::paintOverlay(QPainter& painter) const {
    if (!m_dragging) return;
    // Zieh-Vorschau: dünne Linie mit weißem Außen- und schwarzem Innenrahmen.
    // Cosmetic-Pinsel: Breite in Bildschirm-Pixel, wird NICHT mit dem Zoom
    // skaliert -> Rahmen bleibt bei jedem Zoom dünn (1-2px).
    QPen whitePen(QColor(255, 255, 255, 230), 2);
    QPen blackPen(QColor(0, 0, 0, 230), 1);
    whitePen.setCosmetic(true);
    blackPen.setCosmetic(true);

    auto drawOutlinedRect = [&](const QRectF& r) {
        painter.setPen(whitePen);
        painter.drawRect(r);
        painter.setPen(blackPen);
        painter.drawRect(r);
    };
    auto drawOutlinedEllipse = [&](const QRectF& r) {
        painter.setPen(whitePen);
        painter.drawEllipse(r);
        painter.setPen(blackPen);
        painter.drawEllipse(r);
    };

    painter.setBrush(Qt::NoBrush);
    if (m_mode == Lasso) {
        if (m_points.size() < 2) return;
        painter.setPen(whitePen);
        const QPolygonF line = m_points.translated(0.5, 0.5);   // Pixelmitten
        painter.drawPolyline(line);
        painter.setPen(blackPen);
        painter.drawPolyline(line);
    } else {
        // Die Maske umfasst Pixel (x1,y1)..(x2,y2) INKLUSIVE – das sind
        // (x2-x1+1)x(y2-y1+1) Pixel. Der visuelle Rahmen muss daher bis
        // an die Unterkante des Endpixels reichen (+1), sonst ist die
        // Vorschau um genau ein Pixel zu klein und deckt sich nicht mit
        // der tatsächlich ausgewählten Fläche.
        // WICHTIG: erst min/max bestimmen, dann +1 an der rechten/unteren
        // Kante. (Früher: QRectF(start, end+1).normalized() – beim Ziehen
        // nach links/oben war die Vorschau dadurch um 1 Pixel verschoben.)
        const qreal left   = qMin(m_start.x(), m_end.x());
        const qreal top    = qMin(m_start.y(), m_end.y());
        const qreal right  = qMax(m_start.x(), m_end.x()) + 1.0;
        const qreal bottom = qMax(m_start.y(), m_end.y()) + 1.0;
        const QRectF vis(QPointF(left, top), QPointF(right, bottom));
        if (m_mode == Ellipse) {
            drawOutlinedEllipse(vis);
        } else {
            // Rechteck ohne Antialiasing -> exakt auf den Pixelkanten.
            painter.save();
            painter.setRenderHint(QPainter::Antialiasing, false);
            drawOutlinedRect(vis);
            painter.restore();
        }
    }
}

// =========================================================================
// MagicWandTool
// =========================================================================

MagicWandTool::MagicWandTool(Document* doc) : m_doc(doc) {}

bool MagicWandTool::mousePress(const QPointF& docPos, Qt::MouseButton button, Qt::KeyboardModifiers) {
    // Rechtsklick: aktuelle Auswahl aufheben.
    if (button == Qt::RightButton) {
        if (m_doc->hasSelection()) m_doc->clearSelection();
        return true;
    }
    if (button != Qt::LeftButton) return false;
    QPoint p(int(std::floor(docPos.x())), int(std::floor(docPos.y())));
    if (p.x() < 0 || p.x() >= m_doc->width() || p.y() < 0 || p.y() >= m_doc->height())
        return false;
    // Quelle: aktive Ebene oder Komposit (ebenenübergreifend).
    QImage src = m_crossLayer ? m_doc->composite()
                              : (m_doc->activeLayer() ? m_doc->activeLayer()->image : QImage());
    if (src.isNull()) return false;
    QImage mask = (m_matchMode == Contiguous)
        ? floodFillMask(src, p, m_tolerance)
        : globalMatchMask(src, src.pixel(p), m_tolerance);
    m_doc->setSelection(mask);
    return true;
}

// =========================================================================
// FillTool
// =========================================================================

FillTool::FillTool(Document* doc, ColorState* cs, History* hist)
    : m_doc(doc), m_colors(cs), m_history(hist) {}

bool FillTool::mousePress(const QPointF& docPos, Qt::MouseButton button, Qt::KeyboardModifiers) {
    if (button != Qt::LeftButton && button != Qt::RightButton) return false;
    Layer* lay = m_doc->activeLayer();
    if (!lay) return false;
    if (lay->locked) return false;  // Ebene gesperrt
    QPoint p(int(std::floor(docPos.x())), int(std::floor(docPos.y())));
    if (p.x() < 0 || p.x() >= m_doc->width() || p.y() < 0 || p.y() >= m_doc->height())
        return false;

    // Klick neben die Auswahl: nichts tun (vorher wurde IN der Auswahl gefüllt).
    if (m_doc->hasSelection() && !m_doc->selectionRegion().contains(p)) return false;

    const bool erase = (button == Qt::RightButton);   // Rechtsklick = löschen
    QImage src = m_crossLayer ? m_doc->composite() : lay->image;
    QImage mask = (m_matchMode == Contiguous)
        ? floodFillMask(src, p, m_tolerance)
        : globalMatchMask(src, src.pixel(p), m_tolerance);

    QImage before = lay->image.copy();
    const int w = m_doc->width(), h = m_doc->height();
    const int maskBpl = mask.bytesPerLine();
    const uchar* mbits = mask.constBits();
    const int imgBpl   = lay->image.bytesPerLine();
    QRgb* ibits = reinterpret_cast<QRgb*>(lay->image.bits());

    QColor c = m_colors->activeColor();
    // Löschstärke aus Alpha (255 = voll, 0 = gar nicht).
    const float eraseStrength = (erase ? (c.alpha() / 255.0f) : 1.0f);
    const int fa = c.alpha();
    const QRgb prem = qRgba(c.red() * fa / 255, c.green() * fa / 255,
                            c.blue() * fa / 255, fa);

    // Auswahl als zusätzliches Limit.
    const bool hasSel = m_doc->hasSelection();
    const QImage selMask = hasSel ? m_doc->selectionMask() : QImage();
    const uchar* sbits = hasSel ? selMask.constBits() : nullptr;
    const int selBpl   = hasSel ? selMask.bytesPerLine() : 0;

    const float keep = 1.0f - eraseStrength;
    for (int y = 0; y < h; ++y) {
        const uchar* mrow = mbits + y * maskBpl;
        const uchar* srow = sbits ? (sbits + y * selBpl) : nullptr;
        QRgb* irow = ibits + y * (imgBpl / 4);
        for (int x = 0; x < w; ++x) {
            if (mrow[x] == 0) continue;
            if (srow && srow[x] == 0) continue;
            if (erase) {
                // Rechtsklick = löschen: Pixel alpha-mäßig reduzieren.
                // keep=0 (volle Löschstärke) macht den Pixel transparent.
                const QRgb cur = irow[x];
                const int newA = qRound(qAlpha(cur) * keep);
                const int newR = qRound(qRed(cur)   * keep);
                const int newG = qRound(qGreen(cur) * keep);
                const int newB = qRound(qBlue(cur)  * keep);
                irow[x] = qRgba(newR, newG, newB, newA);
            } else {
                // Halbtransparente Füllfarbe überzeichnet die Pixel.
                irow[x] = blendOver(prem, irow[x]);
            }
        }
    }
    emit m_doc->changed();
    QRect full(0, 0, w, h);
    m_history->push(new StrokeCommand(m_doc, m_doc->activeLayerIndex(),
                                       full, before, lay->image.copy(full),
                                       erase ? "Bereich löschen" : "Füllen"));
    return true;
}

// =========================================================================
// MoverTool (Auswahl verschieben / ausgewählte Pixel verschieben)
// =========================================================================

MoverTool::MoverTool(Document* doc, History* hist)
    : m_doc(doc), m_history(hist) {}

bool MoverTool::mousePress(const QPointF& docPos, Qt::MouseButton button, Qt::KeyboardModifiers) {
    // Rechtsklick: NUR die Auswahl aufheben. Die Pixel bleiben, wo sie sind.
    // Ein schwebender Paste-Buffer wird dafür auf die Ebene gestempelt
    // (übernommen), damit der eingefügte Inhalt erhalten bleibt. Ohne Buffer
    // wird ausschließlich die Auswahlmaske gelöscht – die Ebene unangetastet.
    if (button == Qt::RightButton) {
        // Gesperrte Ebene nimmt nichts an: der Buffer schwebt weiter.
        if (m_doc->hasPasteBuffer() && m_doc->activeLayerLocked()) return true;
        if (m_doc->hasPasteBuffer() && m_doc->activeLayer()) {
            Layer* lay = m_doc->activeLayer();
            QRect full(0, 0, m_doc->width(), m_doc->height());
            QImage before = lay->image.copy(full);
            m_doc->stampPasteBuffer();
            QImage after = lay->image.copy(full);
            m_history->push(new StrokeCommand(m_doc, m_doc->activeLayerIndex(),
                                              full, before, after, "Einfügen"));
            m_doc->clearPasteBuffer();
            m_mode = Pixels;
        }
        m_doc->clearSelection();
        if (onRightClickSwitchToSelect) onRightClickSwitchToSelect();
        return true;
    }
    if (button != Qt::LeftButton) return false;
    // Paste-Modus ohne Buffer (z. B. Datei wurde geschlossen): zurück zu Pixel,
    // sonst ließe sich nichts mehr verschieben.
    if (m_mode == Paste && !m_doc->hasPasteBuffer()) m_mode = Pixels;
    // Umgekehrt: solange etwas schwebt, wird immer der Buffer bewegt (er kann
    // bei gesperrter Ebene auch einen Moduswechsel überdauern).
    if (m_doc->hasPasteBuffer()) m_mode = Paste;
    m_dragKind = DragKind::None;
    m_delta = QPoint();
    // Zuerst pruefen, ob ein Eck-Knoten getroffen wurde -> Resize statt Move.
    if (m_doc->hasSelection() || m_doc->hasPasteBuffer()) {
        DragKind hk = hitTestHandle(docPos);
        if (hk != DragKind::None) {
            beginResize(docPos, hk);
            return true;
        }
    }
    m_pressPos = docPos;
    // Paste-Modus: schwebenden Buffer verschieben.
    if (m_mode == Paste) {
        m_pasteStart = m_doc->pasteOffset();
        m_dragging = true;
        return true;
    }
    if (!m_doc->hasSelection()) return false;
    m_origMask = m_doc->selectionMask().copy();
    if (m_mode == Pixels) {
        Layer* lay = m_doc->activeLayer();
        if (!lay) return false;
        if (lay->locked) return false;  // Ebene gesperrt: Pixel nicht verschieben
        // Originalzustand der Ebene sichern.
        m_beforeImage = lay->image.copy();
        // Ausgewählte Pixel einmalig erfassen (nur die Auswahl, Rest transparent).
        const int w = m_doc->width();
        const int h = m_doc->height();
        m_capturedPixels = QImage(w, h, QImage::Format_ARGB32_Premultiplied);
        m_capturedPixels.fill(Qt::transparent);
        const uchar* mb = m_origMask.constBits();
        const int mbpl = m_origMask.bytesPerLine();
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x)
                if (mb[y * mbpl + x] != 0)
                    m_capturedPixels.setPixel(x, y, m_beforeImage.pixel(x, y));
    }
    // Erst hier: bei gesperrter Ebene darf kein Ziehvorgang beginnen.
    m_dragging = true;
    return true;
}

void MoverTool::mouseMove(const QPointF& docPos, Qt::KeyboardModifiers) {
    if (!m_dragging) return;
    // Resize-Modus: skaliert Pixel + Auswahl (Pixels), nur Auswahl (Selection)
    // oder Paste-Buffer (Paste).
    if (m_dragKind == DragKind::ResizeTL
        || m_dragKind == DragKind::ResizeTR
        || m_dragKind == DragKind::ResizeBL
        || m_dragKind == DragKind::ResizeBR) {
        updateResize(docPos);
        return;
    }
    // Gesamt-Delta in ganzen Pixeln seit dem Anklicken: der angefasste Pixel
    // bleibt exakt unter der Maus. (Früher wurden gerundete Einzelschritte
    // addiert – dabei rutschte die Auswahl der Maus davon.)
    const QPoint total = pixelAt(docPos) - pixelAt(m_pressPos);
    if (total == m_delta) return;
    m_delta = total;
    if (m_mode == Paste) {
        const QPoint d = m_pasteStart + total - m_doc->pasteOffset();
        m_doc->movePasteBuffer(d.x(), d.y());
        m_doc->selectPasteBuffer();   // Auswahl folgt dem Buffer
        return;
    }
    if (m_mode == Selection) {
        m_doc->setSelection(shiftedMask(total));
        return;
    }
    // Pixel-Modus: Ebene auf Original zurücksetzen, Quellbereich löschen,
    // erfasste Pixel frisch an die Zielposition stempeln.
    Layer* lay = m_doc->activeLayer();
    if (!lay) return;
    // 1) Ebene auf den Originalzustand zurücksetzen.
    {
        QPainter p(&lay->image);
        p.setCompositionMode(QPainter::CompositionMode_Source);
        p.drawImage(0, 0, m_beforeImage);
    }
    // 2) Quellbereich (Original-Auswahl) löschen.
    {
        QPainter p(&lay->image);
        p.setCompositionMode(QPainter::CompositionMode_DestinationOut);
        p.drawImage(0, 0, m_origMask);
    }
    // 3) Erfasste Pixel an die Zielposition stempeln (SourceOver).
    {
        QPainter p(&lay->image);
        p.drawImage(total.x(), total.y(), m_capturedPixels);
    }
    // 4) Auswahlmaske = Originalmaske um Gesamt-Delta verschoben.
    m_doc->setSelection(shiftedMask(total));
}

// Auswahlmaske vom Beginn des Ziehens, um d verschoben.
QImage MoverTool::shiftedMask(const QPoint& d) const {
    QImage mask(m_origMask.size(), QImage::Format_Alpha8);
    mask.fill(0);
    QPainter p(&mask);
    p.setCompositionMode(QPainter::CompositionMode_Source);
    p.drawImage(d, m_origMask);
    p.end();
    return mask;
}

void MoverTool::finish() { mouseRelease(QPointF(), Qt::LeftButton); }

void MoverTool::mouseRelease(const QPointF&, Qt::MouseButton button) {
    if (button != Qt::LeftButton) return;
    if (!m_dragging) return;
    // Wenn wir am Resizen waren, Resize abschließen.
    const bool wasResize = (m_dragKind != DragKind::None
                            && m_dragKind != DragKind::Move);
    if (wasResize) {
        endResize();
        return;
    }
    m_dragging = false;
    // Nur geklickt oder zurück an den Start gezogen: kein Verlaufsschritt.
    if (m_mode == Pixels && !m_delta.isNull() && m_doc->activeLayer()) {
        QRect full(0, 0, m_doc->width(), m_doc->height());
        QImage after = m_doc->activeLayer()->image.copy(full);
        m_history->push(new StrokeCommand(m_doc, m_doc->activeLayerIndex(),
                                          full, m_beforeImage, after,
                                          "Auswahl verschieben"));
    }
    // Paste-Modus: beim Loslassen wird noch nicht gestempelt — der Buffer
    // schwebt weiter, bis Enter (übernehmen) oder Werkzeugwechsel.
}

void MoverTool::keyPress(QKeyEvent* e) {
    if (m_doc->hasPasteBuffer()) m_mode = Paste;
    if (m_mode != Paste) return;
    if (e->key() == Qt::Key_Return || e->key() == Qt::Key_Enter) {
        // Gesperrte Ebene nimmt nichts an: der Buffer schwebt weiter, bis eine
        // freie Ebene gewählt, die Sperre gelöst oder Esc gedrückt wird.
        if (m_doc->hasPasteBuffer() && m_doc->activeLayerLocked()) {
            e->accept();
            return;
        }
        // Übernehmen: auf Ebene stempeln + Verlauf.
        Layer* lay = m_doc->activeLayer();
        if (lay && m_doc->hasPasteBuffer()) {
            QRect full(0, 0, m_doc->width(), m_doc->height());
            QImage before = lay->image.copy(full);
            m_doc->stampPasteBuffer();
            QImage after = lay->image.copy(full);
            m_history->push(new StrokeCommand(m_doc, m_doc->activeLayerIndex(),
                                              full, before, after, "Einfügen"));
        }
        m_doc->clearPasteBuffer();
        m_mode = Pixels;      // zurück in den Pixel-Modus (Default nach Paste)
        emit m_doc->changed();
        e->accept();
    } else if (e->key() == Qt::Key_Escape) {
        m_doc->clearPasteBuffer();
        m_mode = Pixels;      // zurück in den Pixel-Modus (Default nach Paste)
        emit m_doc->changed();
        e->accept();
    }
}

void MoverTool::paintOverlay(QPainter& painter) const {
    // Aktuellen Zoom cachen (für Handle-Größe und Hit-Testing in doc-Koordinaten).
    m_viewZoom = painter.transform().m11();
    if (m_viewZoom <= 0.0) m_viewZoom = 1.0;

    // Eck-Knoten zeichnen, wenn eine Auswahl oder Paste-Buffer existiert.
    const QRectF b = const_cast<MoverTool*>(this)->selectionBoundsF();
    if (b.isNull() || b.width() <= 0 || b.height() <= 0) return;

    drawHandle(painter, b.topLeft());
    drawHandle(painter, b.topRight());
    drawHandle(painter, b.bottomLeft());
    drawHandle(painter, b.bottomRight());
}

// Handle-Größe in Bildschirm-Pixeln (unabhängig vom Zoom).
// Der Painter ist bereits in Dokument-Koordinaten (transformiert),
// daher zeichnen wir ein Rechteck in doc-Koordinaten, dessen Größe
// = handleScreenSize / zoom ist. So bleiben die Handle-Quadrate auf
// dem Bildschirm immer gleich groß.
void MoverTool::drawHandle(QPainter& painter, const QPointF& docCorner) const {
    const qreal hs = 5.0 / m_viewZoom;   // halbe Handle-Größe in doc-Pixeln
    QRectF rect(docCorner.x() - hs, docCorner.y() - hs, hs * 2, hs * 2);
    painter.setBrush(QColor(80, 160, 255, 230));
    painter.setPen(QPen(QColor(255, 255, 255, 230), 1.0 / m_viewZoom));
    painter.drawRect(rect);
}

QRectF MoverTool::selectionBoundsF() const {
    if (m_doc->hasPasteBuffer()) {
        QRect r = m_doc->pasteBounds();
        return QRectF(r);
    }
    if (m_doc->hasSelection()) {
        QRect r = m_doc->selectionBounds();
        return QRectF(r);
    }
    return QRectF();
}

MoverTool::DragKind MoverTool::hitTestHandle(const QPointF& docPos) const {
    const QRectF b = selectionBoundsF();
    if (b.isNull() || b.width() <= 0 || b.height() <= 0) return DragKind::None;
    qreal tol = 6.0 / qMax(0.001, m_viewZoom);   // etwas größere Hit-Zone
    // Kleine Auswahl: die Mitte muss zum Verschieben frei bleiben, sonst
    // liegen die Hit-Zonen der vier Ecken über der ganzen Auswahl.
    if (b.contains(docPos)) tol = qMin(tol, qMin(b.width(), b.height()) / 4.0);
    auto near = [&](const QPointF& c) {
        return qAbs(docPos.x() - c.x()) <= tol && qAbs(docPos.y() - c.y()) <= tol;
    };
    if (near(b.topLeft()))     return DragKind::ResizeTL;
    if (near(b.topRight()))    return DragKind::ResizeTR;
    if (near(b.bottomLeft()))  return DragKind::ResizeBL;
    if (near(b.bottomRight())) return DragKind::ResizeBR;
    return DragKind::None;
}

void MoverTool::beginResize(const QPointF& docPos, DragKind kind) {
    // Nur im Pixels-Modus werden die Ebenen-Pixel mitskaliert.
    // Im Selection-Modus wird nur die Maske skaliert.
    // Im Paste-Modus wird nur der Paste-Buffer skaliert.
    m_dragKind = kind;
    m_dragging = true;
    m_resizeOrigBounds = selectionBoundsF();
    m_resizeRect = m_resizeOrigBounds.toRect();
    m_resizeOrigPaste = m_doc->pasteBuffer();

    // Gegenüberliegende Ecke als Anker (bleibt während Resize fix).
    const QRectF& b = m_resizeOrigBounds;
    switch (kind) {
        case DragKind::ResizeTL: m_resizeAnchor = b.bottomRight(); break;
        case DragKind::ResizeTR: m_resizeAnchor = b.bottomLeft();  break;
        case DragKind::ResizeBL: m_resizeAnchor = b.topRight();    break;
        case DragKind::ResizeBR: m_resizeAnchor = b.topLeft();     break;
        default: break;
    }

    // Auswahlmaske in JEDEM Modus sichern – auch im Selection-Modus,
    // sonst ist sie beim Skalieren null (Absturz).
    m_resizeOrigMask = m_doc->hasSelection()
        ? m_doc->selectionMask().copy() : QImage();

    if (m_mode == Pixels) {
        Layer* lay = m_doc->activeLayer();
        if (!lay) { m_dragKind = DragKind::None; m_dragging = false; return; }
        if (lay->locked) { m_dragKind = DragKind::None; m_dragging = false; return; }
        m_resizeBeforeImage = lay->image.copy();
        // Auswahl-Pixel auf full-doc Bild kopieren (maskiert).
        const int w = m_doc->width(), h = m_doc->height();
        m_resizeOrigPixels = QImage(w, h, QImage::Format_ARGB32_Premultiplied);
        m_resizeOrigPixels.fill(Qt::transparent);
        const uchar* mb = m_resizeOrigMask.constBits();
        const int mbpl = m_resizeOrigMask.bytesPerLine();
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x)
                if (mb[y * mbpl + x] != 0)
                    m_resizeOrigPixels.setPixel(x, y, m_resizeBeforeImage.pixel(x, y));
    }
}

void MoverTool::endResize() {
    if (m_mode == Pixels && m_doc->activeLayer()
        && m_resizeRect != m_resizeOrigBounds.toRect()) {
        QRect full(0, 0, m_doc->width(), m_doc->height());
        QImage after = m_doc->activeLayer()->image.copy(full);
        m_history->push(new StrokeCommand(m_doc, m_doc->activeLayerIndex(),
                                          full, m_resizeBeforeImage, after,
                                          "Auswahl skalieren"));
    }
    m_dragKind = DragKind::None;
    m_dragging = false;
}

void MoverTool::updateResize(const QPointF& docPos) {
    // Neue Bounds aus Anker (gegenüberliegende Ecke) und Mausposition, immer
    // auf ganzen Pixelkanten und mindestens 1 Pixel groß.
    const QPoint anchor = m_resizeAnchor.toPoint();
    QPoint cur(qBound(0, qRound(docPos.x()), m_doc->width()),
               qBound(0, qRound(docPos.y()), m_doc->height()));
    const bool right  = m_dragKind == DragKind::ResizeTR || m_dragKind == DragKind::ResizeBR;
    const bool bottom = m_dragKind == DragKind::ResizeBL || m_dragKind == DragKind::ResizeBR;
    if (cur.x() == anchor.x()) cur.rx() += right  ? 1 : -1;
    if (cur.y() == anchor.y()) cur.ry() += bottom ? 1 : -1;
    const QRect newRect(qMin(anchor.x(), cur.x()), qMin(anchor.y(), cur.y()),
                        qAbs(cur.x() - anchor.x()), qAbs(cur.y() - anchor.y()));
    if (newRect == m_resizeRect) return;
    m_resizeRect = newRect;

    // Paste-Buffer: immer vom ORIGINAL aus skalieren. (Früher vom bereits
    // skalierten Bild – dadurch wuchs es bei jeder Mausbewegung weiter.)
    if (m_mode == Paste) {
        if (m_resizeOrigPaste.isNull()) return;
        m_doc->setPasteBuffer(scaleNearest(m_resizeOrigPaste, newRect.size()),
                              newRect.topLeft());
        m_doc->selectPasteBuffer();
        return;
    }

    const QRect origRect = m_resizeOrigBounds.toRect();
    if (m_mode == Pixels) {
        Layer* lay = m_doc->activeLayer();
        if (!lay) return;
        QPainter p(&lay->image);
        // 1) Ebene auf Originalzustand zuruecksetzen.
        p.setCompositionMode(QPainter::CompositionMode_Source);
        p.drawImage(0, 0, m_resizeBeforeImage);
        // 2) Original-Auswahlbereich loeschen.
        p.setCompositionMode(QPainter::CompositionMode_DestinationOut);
        p.drawImage(0, 0, m_resizeOrigMask);
        // 3) Erfasste Pixel auf neue Groesse skalieren + stempeln.
        p.setCompositionMode(QPainter::CompositionMode_SourceOver);
        p.drawImage(newRect.topLeft(),
                    scaleNearest(m_resizeOrigPixels.copy(origRect), newRect.size()));
    }
    // Auswahlmaske mit derselben Abbildung skalieren und uebernehmen.
    QImage fullMask(m_doc->width(), m_doc->height(), QImage::Format_Alpha8);
    fullMask.fill(0);
    QPainter pm(&fullMask);
    pm.setCompositionMode(QPainter::CompositionMode_Source);
    pm.drawImage(newRect.topLeft(),
                 scaleNearest(m_resizeOrigMask.copy(origRect), newRect.size()));
    pm.end();
    m_doc->setSelection(fullMask);
}

// =========================================================================
// PipetteTool
// =========================================================================

PipetteTool::PipetteTool(Document* doc, ColorState* cs)
    : m_doc(doc), m_colors(cs) {}

bool PipetteTool::mousePress(const QPointF& docPos, Qt::MouseButton button, Qt::KeyboardModifiers) {
    if (button != Qt::LeftButton) return false;
    Layer* lay = m_doc->activeLayer();
    if (!lay) return false;
    QPoint p(int(std::floor(docPos.x())), int(std::floor(docPos.y())));
    if (p.x() < 0 || p.x() >= m_doc->width() || p.y() < 0 || p.y() >= m_doc->height())
        return false;
    // Quelle: aktive Ebene oder Komposit (ebenenübergreifend).
    QImage src = m_crossLayer ? m_doc->composite() : lay->image;
    // pixelColor() rechnet das premultiplied Format zurück: halbtransparente
    // Pixel liefern so ihre echte Farbe samt Deckkraft (vorher zu dunkel).
    const QColor col = QColor::fromRgba(src.pixelColor(p).rgba());
    if (col.alpha() == 0) return false;   // leerer Pixel hat keine Farbe
    m_colors->setActiveColor(col);
    return true;
}

// =========================================================================
// FormTool
// =========================================================================

FormTool::FormTool(Document* doc, ColorState* cs, History* hist)
    : m_doc(doc), m_colors(cs), m_history(hist) {}

bool FormTool::mousePress(const QPointF& docPos, Qt::MouseButton button, Qt::KeyboardModifiers) {
    if (button != Qt::LeftButton && button != Qt::RightButton) return false;
    Layer* lay = m_doc->activeLayer();
    if (!lay || lay->locked) return false;   // Ebene gesperrt
    m_dragging = true;
    m_erasing = (button == Qt::RightButton);   // Rechtsklick = löschen
    m_layerIndex = m_doc->activeLayerIndex();
    m_before = lay->image.copy();
    m_dirtyRect = QRect();
    m_start = m_end = pixelAt(docPos);
    applyShape();
    return true;
}

void FormTool::mouseMove(const QPointF& docPos, Qt::KeyboardModifiers) {
    if (!m_dragging) return;
    const QPoint p = pixelAt(docPos);
    if (p == m_end) return;
    m_end = p;
    applyShape();
}

void FormTool::mouseRelease(const QPointF& docPos, Qt::MouseButton button) {
    if (button != Qt::LeftButton && button != Qt::RightButton) return;
    if (!m_dragging) return;
    // Die Loslass-Position ist der verbindliche Endpunkt.
    mouseMove(docPos, Qt::NoModifier);
    finish();
}

// Schließt die Form ab: Verlaufsschritt mit genau dem geänderten Bereich.
void FormTool::finish() {
    if (!m_dragging) return;
    m_dragging = false;
    Layer* lay = m_doc->layer(m_layerIndex);
    if (lay && !m_dirtyRect.isEmpty()) {
        const QString word = m_erasing ? "löschen" : "form";
        QString name;
        switch (m_mode) {
            case Rectangle: name = "Rechteck-" + word; break;
            case Ellipse:   name = "Kreis-" + word;    break;
            case Triangle:  name = "Dreieck-" + word;  break;
            case Line:      name = "Linie-" + word;    break;
        }
        m_history->push(new StrokeCommand(m_doc, m_layerIndex, m_dirtyRect,
                                          m_before.copy(m_dirtyRect),
                                          lay->image.copy(m_dirtyRect), name));
    }
    m_before = QImage();
    m_dirtyRect = QRect();
}

// Zeichnet die Form live in die Ebene: vorherige Fassung zurücksetzen, neue
// Fassung zeichnen. Vorschau und Ergebnis sind dadurch IMMER identisch –
// auch beim Löschen, mit Auswahl, Spiegelung und Ebenen darüber.
void FormTool::applyShape() {
    Layer* lay = m_doc->layer(m_layerIndex);
    if (!lay) return;
    QPainter p(&lay->image);
    if (!m_dirtyRect.isEmpty()) {
        p.setCompositionMode(QPainter::CompositionMode_Source);
        p.drawImage(m_dirtyRect.topLeft(), m_before, m_dirtyRect);
    }
    QPoint pos;
    const QImage img = renderShape(&pos);
    m_dirtyRect = img.isNull() ? QRect() : QRect(pos, img.size());
    if (!img.isNull()) {
        // Beim Löschen zählt nur die Deckkraft (Alpha der Farbe = Löschstärke).
        p.setCompositionMode(m_erasing ? QPainter::CompositionMode_DestinationOut
                                       : QPainter::CompositionMode_SourceOver);
        p.drawImage(pos, img);
    }
    p.end();
    emit m_doc->changed();
}

// Bereich, den die Form (ohne Spiegelung) höchstens bedeckt.
QRect FormTool::shapeBounds() const {
    const QRect r = pixelRect(m_start, m_end);
    if (m_mode != Line) return r;   // Rahmen liegt komplett INNEN
    const int t = m_strokeWidth;
    return t == 1 ? r : r.adjusted(-t, -t, t, t);
}

// Deckkraft-Maske der Form für den Ausschnitt "area" (Dokumentkoordinaten).
// Die Außenkante liegt immer exakt auf Start- und Endpixel der Maus; die
// Rahmendicke wächst nach innen.
QImage FormTool::shapeMask(const QRect& area) const {
    QImage argb(area.size(), QImage::Format_ARGB32_Premultiplied);
    argb.fill(Qt::transparent);
    const QRect r = pixelRect(m_start, m_end);
    const int w = r.width(), h = r.height(), t = m_strokeWidth;

    QPainter p(&argb);
    p.translate(-area.topLeft());

    if (m_mode == Rectangle) {
        p.fillRect(r, Qt::black);
        const QRect inner = r.adjusted(t, t, -t, -t);
        if (!m_filled && w > 2 * t && h > 2 * t) {
            p.setCompositionMode(QPainter::CompositionMode_Clear);
            p.fillRect(inner, Qt::black);
        }
    } else if (m_mode == Line) {
        if (t == 1) {
            bresenham(m_start, m_end, [&](int x, int y) {
                if (area.contains(x, y)) p.fillRect(x, y, 1, 1, Qt::black);
            });
        } else if (w == 1 || h == 1) {
            // Waagerecht/senkrecht (oder nur ein Klick): exaktes Rechteck.
            QRect bar = r;
            if (h == 1) { bar.moveTop(r.top() - t / 2);   bar.setHeight(t); }
            if (w == 1) { bar.moveLeft(r.left() - t / 2); bar.setWidth(t); }
            p.fillRect(bar, Qt::black);
        } else {
            // Schräg: durch die Pixelmitten, Enden um einen halben Pixel
            // verlängert, damit Start- und Endpixel ganz bedeckt sind.
            const qreal even = (t % 2) ? 0.5 : 0.0;
            const QPointF off = (w >= h) ? QPointF(0.5, even) : QPointF(even, 0.5);
            QLineF line(m_start + off, m_end + off);
            const QPointF ext = (line.p2() - line.p1()) * (0.5 / line.length());
            p.setRenderHint(QPainter::Antialiasing, true);
            p.setPen(QPen(Qt::black, t, Qt::SolidLine, Qt::FlatCap));
            p.drawLine(QLineF(line.p1() - ext, line.p2() + ext));
        }
    } else if (t == 1) {
        // Dicke 1: harte Kanten, nur ganze Pixel. Der Rahmen besteht aus allen
        // Pixeln der Form, die oben/unten/links/rechts an "außen" grenzen.
        auto left = [&](int y) {
            if (y < 0 || y >= h) return w;   // außerhalb: leere Zeile
            return m_mode == Ellipse ? ellipseLeft(w, h, y) : triangleLeft(w, h, y);
        };
        for (int dy = qMax(r.top(), area.top()); dy <= qMin(r.bottom(), area.bottom()); ++dy) {
            const int y = dy - r.top();
            const int l = left(y), e = w - 1 - l;
            // Bereich, der auch in beiden Nachbarzeilen gefüllt ist = innen.
            const int in = qMax(l + 1, qMax(left(y - 1), left(y + 1)));
            const int out = w - 1 - in;
            if (m_filled || in > out) {
                p.fillRect(r.left() + l, dy, e - l + 1, 1, Qt::black);
            } else {
                p.fillRect(r.left() + l, dy, in - l, 1, Qt::black);
                p.fillRect(r.left() + out + 1, dy, e - out, 1, Qt::black);
            }
        }
    } else {
        p.setRenderHint(QPainter::Antialiasing, true);
        p.setPen(Qt::NoPen);
        p.setBrush(Qt::black);
        const QRectF rf(r);
        if (m_mode == Ellipse) {
            p.drawEllipse(rf);
            if (!m_filled && w > 2 * t && h > 2 * t) {
                p.setCompositionMode(QPainter::CompositionMode_DestinationOut);
                p.drawEllipse(rf.adjusted(t, t, -t, -t));
            }
        } else {
            const QPointF a(rf.center().x(), rf.top()), b(rf.bottomLeft()), c(rf.bottomRight());
            p.drawPolygon(QPolygonF{a, b, c});
            // Inneres Dreieck: alle Seiten um t nach innen versetzt. Das ist
            // dasselbe Dreieck, um den Inkreis-Mittelpunkt verkleinert.
            const qreal la = QLineF(b, c).length(), lb = QLineF(a, c).length(),
                        lc = QLineF(a, b).length(), sum = la + lb + lc;
            const qreal radius = rf.width() * rf.height() / sum;
            if (!m_filled && radius > t) {
                const QPointF m = (a * la + b * lb + c * lc) / sum;
                const qreal k = 1.0 - t / radius;
                p.setCompositionMode(QPainter::CompositionMode_DestinationOut);
                p.drawPolygon(QPolygonF{m + (a - m) * k, m + (b - m) * k, m + (c - m) * k});
            }
        }
    }
    p.end();
    return argb.convertToFormat(QImage::Format_Alpha8);
}

// Fertige Form in der aktiven Farbe: inkl. Spiegelkopien, auf Leinwand und
// Auswahl beschnitten. pos = linke obere Ecke im Dokument.
QImage FormTool::renderShape(QPoint* pos) const {
    const int docW = m_doc->width(), docH = m_doc->height();
    const QRect docRect(0, 0, docW, docH);
    auto& mirror = MirrorSettings::instance();
    const int ax2 = qRound(mirror.axisX(docW) * 2.0);
    const int ay2 = qRound(mirror.axisY(docH) * 2.0);
    QVector<QPair<bool, bool>> variants{{false, false}};
    variants += mirror.variants();
    auto flipped = [&](const QRect& q, const QPair<bool, bool>& v) {
        QRect o = q;
        if (v.first)  o.moveLeft(ax2 - 1 - q.right());
        if (v.second) o.moveTop(ay2 - 1 - q.bottom());
        return o;
    };

    // Nur den Teil berechnen, der (direkt oder gespiegelt) sichtbar ist.
    QRect visible, target;
    for (const auto& v : variants) visible |= flipped(docRect, v);
    const QRect area = shapeBounds() & visible;
    if (area.isEmpty()) return QImage();
    for (const auto& v : variants) target |= flipped(area, v);
    target &= docRect;
    if (target.isEmpty()) return QImage();

    // Ohne Spiegelung ist die Maske schon das Ergebnis (area == target).
    const QImage mask = shapeMask(area);
    QImage cover = mask;
    if (variants.size() > 1) {
        cover = QImage(target.size(), QImage::Format_Alpha8);
        cover.fill(0);
    }
    for (const auto& v : variants) {
        if (variants.size() == 1) break;
        const QRect dst = flipped(area, v);
        const QRect vis = dst & target;
        for (int y = vis.top(); y <= vis.bottom(); ++y) {
            const uchar* s = mask.constScanLine(v.second ? dst.bottom() - y : y - dst.top());
            uchar* d = cover.scanLine(y - target.top());
            for (int x = vis.left(); x <= vis.right(); ++x) {
                const uchar a = s[v.first ? dst.right() - x : x - dst.left()];
                uchar& o = d[x - target.left()];
                if (a > o) o = a;
            }
        }
    }

    // Farbe für jede der 256 Deckkraft-Stufen nur einmal berechnen.
    const QColor col = m_colors->activeColor();
    QRgb shade[256];
    for (int a = 0; a < 256; ++a)
        shade[a] = qPremultiply(qRgba(col.red(), col.green(), col.blue(),
                                      a * col.alpha() / 255));

    const bool hasSel = m_doc->hasSelection();
    const QImage sel = hasSel ? m_doc->selectionMask() : QImage();
    QImage out(target.size(), QImage::Format_ARGB32_Premultiplied);
    for (int y = 0; y < out.height(); ++y) {
        const uchar* c = cover.constScanLine(y);
        const uchar* sl = hasSel ? sel.constScanLine(y + target.top()) + target.left() : nullptr;
        QRgb* o = reinterpret_cast<QRgb*>(out.scanLine(y));
        for (int x = 0; x < out.width(); ++x)
            o[x] = (sl && !sl[x]) ? 0u : shade[c[x]];
    }
    *pos = target.topLeft();
    return out;
}

// =========================================================================
// TextTool
// =========================================================================

TextTool::TextTool(Document* doc, ColorState* cs, History* hist)
    : m_doc(doc), m_colors(cs), m_history(hist) {}

bool TextTool::mousePress(const QPointF& docPos, Qt::MouseButton button, Qt::KeyboardModifiers) {
    if (button != Qt::LeftButton) return false;
    // Bereits laufende Eingabe abschließen, dann neue beginnen.
    finish();
    Layer* lay = m_doc->activeLayer();
    if (!lay || lay->locked) return false;  // Ebene gesperrt
    m_editing = true;
    m_pos = pixelAt(docPos);
    m_text.clear();
    emit m_doc->changed();
    return true;
}

void TextTool::keyPress(QKeyEvent* e) {
    if (!m_editing) return;
    e->accept();
    if (e->key() == Qt::Key_Escape) {
        m_editing = false; m_text.clear();
    } else if (e->key() == Qt::Key_Return || e->key() == Qt::Key_Enter) {
        finish();
        return;
    } else if (e->key() == Qt::Key_Backspace) {
        // Zeichen aus zwei Einheiten (z. B. Emoji) ganz entfernen.
        const bool pair = m_text.size() > 1 && m_text.back().isLowSurrogate();
        m_text.chop(pair ? 2 : 1);
    } else {
        // Druckbare Zeichen übernehmen.
        const QString t = e->text();
        if (t.isEmpty() || !(t.at(0).isPrint() || t.at(0).isSurrogate())) return;
        m_text += t;
    }
    emit m_doc->changed();
}

// Größe ändern: ein gerade getippter Text wird sofort neu dargestellt.
void TextTool::setFontSize(int s) {
    s = qBound(6, s, 400);
    if (s == m_fontSize) return;
    m_fontSize = s;
    if (m_editing) emit m_doc->changed();
}

// Text als Bild in Dokumentauflösung. Vorschau und Ergebnis benutzen beide
// genau dieses Bild und sind daher Pixel für Pixel gleich. Der Klickpunkt ist
// die linke obere Ecke der Zeile. caret = Position der Schreibmarke.
QImage TextTool::renderText(QPoint* pos, QRect* caret) const {
    QImage out(1, 1, QImage::Format_ARGB32_Premultiplied);
    QFont font;
    font.setPointSize(m_fontSize);
    const QFontMetrics fm(font, &out);
    const QPoint base = m_pos + QPoint(0, fm.ascent());   // Grundlinie
    const int advance = fm.horizontalAdvance(m_text);
    if (caret) *caret = QRect(m_pos.x() + advance, m_pos.y(), 1, fm.height());

    QRect area = fm.boundingRect(m_text) | QRect(0, -fm.ascent(), advance, fm.height());
    area = area.translated(base).adjusted(-2, -2, 2, 2)
         & QRect(0, 0, m_doc->width(), m_doc->height());
    if (m_text.trimmed().isEmpty() || area.isEmpty()) return QImage();

    out = QImage(area.size(), QImage::Format_ARGB32_Premultiplied);
    out.fill(Qt::transparent);
    QPainter p(&out);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.translate(-area.topLeft());
    if (m_doc->hasSelection()) p.setClipRegion(m_doc->selectionRegion());
    p.setFont(font);
    p.setPen(m_colors->activeColor());
    p.drawText(base, m_text);
    p.end();
    *pos = area.topLeft();
    return out;
}

// Übernimmt den Text auf die aktive Ebene (Enter, neuer Klick, Werkzeug- oder
// Dateiwechsel, Speichern).
void TextTool::finish() {
    if (!m_editing) return;
    m_editing = false;
    QPoint pos;
    const QImage img = renderText(&pos);
    m_text.clear();
    Layer* lay = m_doc->activeLayer();
    if (lay && !lay->locked && !img.isNull()) {
        const QRect r(pos, img.size());
        const QImage before = lay->image.copy(r);
        QPainter p(&lay->image);
        p.drawImage(pos, img);
        p.end();
        m_history->push(new StrokeCommand(m_doc, m_doc->activeLayerIndex(), r,
                                          before, lay->image.copy(r), "Text"));
    }
    emit m_doc->changed();
}

void TextTool::paintOverlay(QPainter& painter) const {
    if (!m_editing) return;
    QPoint pos;
    QRect caret;
    const QImage img = renderText(&pos, &caret);
    if (!img.isNull()) {
        // Ganze Dokumentpixel zeigen, so wie der Text gleich im Bild steht.
        painter.setRenderHint(QPainter::SmoothPixmapTransform, false);
        painter.drawImage(QRectF(QRect(pos, img.size())), img);
    }
    // Schreibmarke: weiß mit schwarzem Kern, bei jedem Zoom gleich dünn.
    const QLineF bar(caret.x(), caret.y(), caret.x(), caret.y() + caret.height());
    for (const auto& c : {qMakePair(QColor(Qt::white), 3), qMakePair(QColor(Qt::black), 1)}) {
        QPen pen(c.first, c.second);
        pen.setCosmetic(true);
        painter.setPen(pen);
        painter.drawLine(bar);
    }
}

// =========================================================================
// ToolManager
// =========================================================================

ToolManager::ToolManager(Document* doc, ColorState* cs, History* hist, QObject* parent)
    : QObject(parent), m_doc(doc), m_colors(cs), m_history(hist)
{
    m_pencil        = std::make_unique<PencilTool>(doc, cs, hist);
    m_brush         = std::make_unique<BrushTool>(doc, cs, hist);
    m_rectSelect    = std::make_unique<RectSelectTool>(doc);
    m_magicWand     = std::make_unique<MagicWandTool>(doc);
    m_fill          = std::make_unique<FillTool>(doc, cs, hist);
    m_mover         = std::make_unique<MoverTool>(doc, hist);
    m_pipette       = std::make_unique<PipetteTool>(doc, cs);
    m_text          = std::make_unique<TextTool>(doc, cs, hist);
    m_form          = std::make_unique<FormTool>(doc, cs, hist);

    m_active = m_pencil.get();
}

void ToolManager::setActiveTool(ITool* tool) {
    if (!tool || m_active == tool) return;
    // Angefangenes zuerst abschließen: getippter Text bleibt erhalten, und ein
    // Strich läuft nach dem Wechsel nicht ohne gedrückte Maustaste weiter.
    finishActive();
    m_active = tool;
}

// Multi-Document: alle Tools auf neues Document/History umschwenken.
void ToolManager::setDocument(Document* doc) {
    if (!doc || m_doc == doc) return;
    m_doc = doc;
    for (ITool* t : allTools()) t->setDocument(doc);
}
void ToolManager::setHistory(History* hist) {
    if (!hist || m_history == hist) return;
    m_history = hist;
    for (ITool* t : allTools()) t->setHistory(hist);
}

QList<ITool*> ToolManager::allTools() const {
    return {
        m_pencil.get(),
        m_brush.get(),
        m_rectSelect.get(),
        m_magicWand.get(),
        m_fill.get(),
        m_mover.get(),
        m_pipette.get(),
        m_text.get(),
        m_form.get()
    };
}