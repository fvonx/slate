#include <QDir>
#include <QDropEvent>
#include <QImage>
#include <QMimeData>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalServer>
#include <QLocalSocket>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickItem>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QRegularExpression>
#include <QTemporaryDir>
#include <QtTest>

#include <QSignalSpy>
#include <QNativeGestureEvent>
#include <QPointingDevice>
#include <QWheelEvent>
#include <functional>
#include <cmath>

#include "backend.h"
#include "dotgrid.h"
#include "filepicker.h"
#include "pinchpan.h"
#include "theme.h"
#include "translator.h"

namespace {

bool write(const QString &path, const QByteArray &contents) {
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(contents) == contents.size();
}

int lines(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll().count('\n') : 0;
}

// A hyprctl that answers with response.json beside it and counts its calls.
QString fakeHyprctl(const QString &directory) {
    const QString command = directory + "/hyprctl";
    write(command, "#!/bin/bash\necho >> '" + directory.toUtf8() + "/calls'\ncat '" + directory.toUtf8()
                       + "/response.json'\n");
    QFile::setPermissions(command, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
    return command;
}

QJsonObject readCatalog(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? QJsonDocument::fromJson(file.readAll()).object() : QJsonObject();
}

// The placeholders in a text, sorted: %1 to %99, and the count (%n, %Ln).
QStringList placeholders(const QString &text) {
    static const QRegularExpression placeholder("%L?(?:[1-9][0-9]?|n)");
    QStringList found;
    for (auto it = placeholder.globalMatch(text); it.hasNext();)
        found << it.next().captured();
    found.sort();
    return found;
}

// Every text the sources hand to qsTr() or tr(), and whether a call passes it
// a count. It walks the code a token at a time, so a string never hides a
// comment or the other way round, C++'s adjacent literals join, and QML's
// single quotes count. A text that isn't a literal can't be in a catalog.
QMap<QString, bool> translatables(const QString &folder, QStringList *problems) {
    QMap<QString, bool> found;
    for (const QFileInfo &info : QDir(folder).entryInfoList({"*.qml", "*.js", "*.cpp", "*.h"}, QDir::Files)) {
        QFile file(info.filePath());
        if (!file.open(QIODevice::ReadOnly))
            continue;
        const QString code = QString::fromUtf8(file.readAll());
        qsizetype i = 0;
        auto literal = [&](QString *text) {
            const QChar quote = code[i++];
            for (; i < code.size() && code[i] != quote; ++i) {
                if (code[i] == '\\' && i + 1 < code.size()) {
                    const QChar escaped = code[++i];
                    const int digits = escaped == 'u' ? 4 : escaped == 'x' ? 2 : 0;
                    bool hex = false;
                    const ushort unit = code.mid(i + 1, digits).toUShort(&hex, 16);
                    if (digits && hex) {
                        *text += QChar(unit);
                        i += digits;
                    } else {
                        *text += escaped == 'n' ? QChar('\n') : escaped == 't' ? QChar('\t') : escaped;
                    }
                } else {
                    *text += code[i];
                }
            }
            ++i;
        };
        auto skipSpace = [&] {
            while (i < code.size() && code[i].isSpace())
                ++i;
        };
        while (i < code.size()) {
            const QChar c = code[i];
            if (code.mid(i, 2) == "//") {
                i = code.indexOf('\n', i);
                if (i < 0)
                    break;
            } else if (code.mid(i, 2) == "/*") {
                i = code.indexOf("*/", i + 2);
                if (i < 0)
                    break;
                i += 2;
            } else if (c == '"' || c == '\'') {
                QString skipped;
                literal(&skipped);
            } else if (c.isLetter() || c == '_') {
                const qsizetype start = i;
                while (i < code.size() && (code[i].isLetterOrNumber() || code[i] == '_'))
                    ++i;
                const QString word = code.mid(start, i - start);
                skipSpace();
                if ((word != "qsTr" && word != "tr") || i >= code.size() || code[i] != '(')
                    continue;
                ++i;
                skipSpace();
                if (i >= code.size() || (code[i] != '"' && code[i] != '\'')) {
                    *problems << info.fileName() + ": not a literal: " + code.mid(start, 40);
                    continue;
                }
                QString text;
                do {
                    literal(&text);
                    skipSpace();
                } while (i < code.size() && code[i] == '"');
                // The arguments after the text, to the call's closing parenthesis.
                int depth = 0, commas = 0;
                while (i < code.size()) {
                    const QChar d = code[i];
                    if (d == '"' || d == '\'') {
                        QString skipped;
                        literal(&skipped);
                        continue;
                    }
                    if (d == '(' || d == '[' || d == '{')
                        ++depth;
                    else if ((d == ')' || d == ']' || d == '}') && depth-- == 0)
                        break;
                    else if (d == ',' && depth == 0)
                        ++commas;
                    ++i;
                }
                found[text] = found.value(text) || commas >= 2;
            } else {
                ++i;
            }
        }
    }
    return found;
}

// An item by name among what is drawn under another; a popup's content is
// not among its window's QObject children.
// The Image on the canvas that shows the file of that name.
QQuickItem *pictureOf(QQuickItem *item, const QString &name) {
    if (item->inherits("QQuickImage") && item->property("source").toString().endsWith(name))
        return item;
    const auto children = item->childItems();
    for (QQuickItem *child : children)
        if (QQuickItem *found = pictureOf(child, name))
            return found;
    return nullptr;
}

QQuickItem *visualChild(QQuickItem *item, const QString &name) {
    if (!item || item->objectName() == name)
        return item;
    for (QQuickItem *child : item->childItems())
        if (QQuickItem *found = visualChild(child, name))
            return found;
    return nullptr;
}

} // namespace

// Stands in for the desktop's file dialog: it counts how often it is asked,
// and the test answers for the user.
class FakePicker : public FilePicker {
    Q_OBJECT

public:
    void openImages() override { ++asked; }
    int asked = 0;
};

// A small picture of one color, written where the test wants it.
QString pictureAt(const QString &path, int width, int height, const QColor &color = Qt::red) {
    QImage image(width, height, QImage::Format_RGB32);
    image.fill(color);
    return image.save(path) ? path : QString();
}

class SlateTests : public QObject {
    Q_OBJECT

private slots:
    void initTestCase() { QQuickStyle::setStyle("Material"); }

    void shapesAreHitByTheirOutline() {
        Board board;
        const int rect = board.add("rect", 0, 0, 100, 60);
        const int circle = board.add("ellipse", 200, 0, 100, 100);
        const int triangle = board.add("triangle", 400, 0, 100, 100);
        QCOMPARE(board.count(), 3);
        QCOMPARE(board.itemAt(50, 30, 0), rect);
        QCOMPARE(board.itemAt(150, 30, 0), 0);
        // The corner of a circle's box is outside the circle, and the top
        // corner of a triangle's box outside the triangle.
        QCOMPARE(board.itemAt(250, 50, 0), circle);
        QCOMPARE(board.itemAt(203, 3, 0), 0);
        QCOMPARE(board.itemAt(450, 80, 0), triangle);
        QCOMPARE(board.itemAt(405, 10, 0), 0);

        // A rhombus reaches its box only at the middle of each side: all
        // four corners of the box are outside it.
        const int rhombus = board.add("rhombus", 600, 0, 100, 60);
        QCOMPARE(board.itemAt(650, 30, 0), rhombus);
        QCOMPARE(board.itemAt(650, 2, 0), rhombus);
        QCOMPARE(board.itemAt(698, 30, 0), rhombus);
        for (const QPointF &corner : {QPointF(605, 5), QPointF(695, 5), QPointF(605, 55), QPointF(695, 55)})
            QCOMPARE(board.itemAt(corner.x(), corner.y(), 0), 0);
        // A connector meets its slanted side, not the corner of its box: on
        // the way to the upper right, halfway along that side.
        const QPointF met = board.edgePoint(rhombus, 650 + 500, 30 - 300);
        QVERIFY(std::abs(met.x() - 675) < 6 && std::abs(met.y() - 15) < 6);
        QVERIFY(met.x() > 675 && met.y() < 15);
        // Its outline is taken hold of by the side nearest: the slanted
        // sides near the left and right corners size its width, those near
        // the top and bottom its height; the middle is for moving it.
        QCOMPARE(board.outlineSide(rhombus, 605, 27, 4), QString("l"));
        QCOMPARE(board.outlineSide(rhombus, 695, 33, 4), QString("r"));
        QCOMPARE(board.outlineSide(rhombus, 655, 3, 4), QString("t"));
        QCOMPARE(board.outlineSide(rhombus, 645, 57, 4), QString("b"));
        QCOMPARE(board.outlineSide(rhombus, 650, 30, 4), QString());
        QCOMPARE(board.outlineSide(rhombus, 603, 3, 4), QString());
        // It is saved and opened as what it is, and its outline can be styled.
        board.selectOnly(rhombus);
        board.setSelectionStroke("dashed");
        Board again;
        again.load(board.toJson());
        QCOMPARE(again.find(rhombus)->kind, QString("rhombus"));
        QCOMPARE(again.find(rhombus)->stroke, QString("dashed"));
        board.removeItem(rhombus);
        board.setSelectionStroke("");

        // A block arrow points right: a shaft through the middle half of
        // its box and a head across all of it, here 30 long.
        const int arrow = board.add("arrow", 800, 0, 100, 60);
        QCOMPARE(board.itemAt(820, 30, 0), arrow);
        QCOMPARE(board.itemAt(872, 5, 0), arrow);
        QCOMPARE(board.itemAt(897, 30, 0), arrow);
        // Above and below the shaft, and beside the point, is not the arrow.
        for (const QPointF &outside : {QPointF(820, 8), QPointF(820, 52), QPointF(896, 5), QPointF(896, 55)})
            QCOMPARE(board.itemAt(outside.x(), outside.y(), 0), 0);
        // A connector from above meets the shaft, not the top of the box,
        // and one from the right meets the point.
        const QPointF onShaft = board.edgePoint(arrow, 850, -500);
        QVERIFY(std::abs(onShaft.x() - 850) < 1 && onShaft.y() < 15 && onShaft.y() > 5);
        const QPointF onPoint = board.edgePoint(arrow, 1500, 30);
        QVERIFY(onPoint.x() > 900 && onPoint.x() < 910 && std::abs(onPoint.y() - 30) < 1);
        // Its tail and point size its length, its shaft and the back of
        // its head its thickness.
        QCOMPARE(board.outlineSide(arrow, 801, 30, 4), QString("l"));
        QCOMPARE(board.outlineSide(arrow, 885, 16, 4), QString("r"));
        QCOMPARE(board.outlineSide(arrow, 830, 16, 4), QString("t"));
        QCOMPARE(board.outlineSide(arrow, 830, 44, 4), QString("b"));
        QCOMPARE(board.outlineSide(arrow, 871, 52, 4), QString("b"));
        QCOMPARE(board.outlineSide(arrow, 835, 30, 4), QString());
        QCOMPARE(board.outlineSide(arrow, 830, 3, 4), QString());
        // Turned a quarter, it points down.
        board.setRotation(arrow, 90);
        QCOMPARE(board.itemAt(850, 75, 0), arrow);
        QCOMPARE(board.itemAt(820, 30, 0), 0);
        board.setRotation(arrow, 0);
        board.selectOnly(arrow);
        board.setSelectionStroke("dotted");
        Board pointed;
        pointed.load(board.toJson());
        QCOMPARE(pointed.find(arrow)->kind, QString("arrow"));
        QCOMPARE(pointed.find(arrow)->stroke, QString("dotted"));
        board.removeItem(arrow);
        board.setSelectionStroke("");

        const int line = board.add("line", 0, 200, 100, 0);
        QCOMPARE(board.itemAt(50, 203, 2), line);
        QCOMPARE(board.itemAt(50, 230, 2), 0);
        // A level line still has bounds a selection rectangle can cross.
        board.selectInRect(40, 150, 20, 100, false);
        QVERIFY(board.isSelected(line));
    }

    void connectionsFollowTheirShapes() {
        Board board;
        const int a = board.add("rect", 0, 0, 100, 100);
        const int b = board.add("rect", 300, 0, 100, 100);
        const int connector = board.link(a, b);
        QVERIFY(connector > 0);
        // Asking again, either way round, gives the same connection.
        QCOMPARE(board.link(b, a), connector);
        QCOMPARE(board.link(a, a), 0);
        QCOMPARE(board.count(), 3);

        // It runs between the facing edges, a little short of each.
        QLineF line = board.line(*board.find(connector));
        QCOMPARE(line.p1(), QPointF(105, 50));
        QCOMPARE(line.p2(), QPointF(295, 50));

        QSignalSpy changes(&board, &QAbstractItemModel::dataChanged);
        board.selectOnly(b);
        changes.clear();
        board.moveSelection(0, 400);
        line = board.line(*board.find(connector));
        // Now b is below and to the right: the connector leaves a's corner
        // side and arrives at b's top.
        QVERIFY(line.p2().y() < 400);
        QVERIFY(line.p2().y() > 380);
        QVERIFY(line.p1().y() > 50);
        // The moved shape and its connector both told the view.
        QCOMPARE(changes.count(), 2);

        // A circle is met on its outline, not its box.
        const int circle = board.add("ellipse", 0, 300, 100, 100);
        const QPointF edge = board.edgePoint(circle, 150, 450);
        QVERIFY(std::abs(std::hypot(edge.x() - 50, edge.y() - 350) - 55) < 0.001);
    }

    void turnedShapesAreHitWhereTheyAreDrawn() {
        Board board;
        // A wide bar, stood on its end about its middle.
        const int bar = board.add("rect", 0, 0, 100, 20);
        board.setRotation(bar, 90);
        QCOMPARE(board.itemAt(50, 50, 0), bar);
        QCOMPARE(board.itemAt(50, -35, 0), bar);
        QCOMPARE(board.itemAt(5, 10, 0), 0);
        const QRectF upright = board.boundsOf(bar);
        QVERIFY(std::abs(upright.x() - 40) < 1e-9 && std::abs(upright.y() + 40) < 1e-9);
        QVERIFY(std::abs(upright.width() - 20) < 1e-9 && std::abs(upright.height() - 100) < 1e-9);

        // A connection meets the bar where it now stands: on its long side.
        const int other = board.add("postit", 300, -65, 150, 150);
        const QLineF line = board.line(*board.find(board.link(bar, other)));
        QVERIFY(std::abs(line.p1().x() - 65) < 1e-6);
        QVERIFY(std::abs(line.p1().y() - 10) < 1e-6);

        // A full turn is no turn, the keys turn every selected shape about
        // its own middle, and one undo puts them back.
        board.setRotation(bar, 450);
        QCOMPARE(board.find(bar)->rotation, 90.0);
        board.selectAll();
        board.rotateSelection(15);
        QCOMPARE(board.find(bar)->rotation, 105.0);
        QCOMPARE(board.find(other)->rotation, 15.0);
        QCOMPARE(board.find(other)->x, 300.0);
        board.undo();
        QCOMPARE(board.find(other)->rotation, 0.0);

        // And it is saved with the board.
        Board again;
        again.load(board.toJson());
        QCOMPARE(again.find(bar)->rotation, 90.0);
        QCOMPARE(again.find(other)->kind, QString("postit"));
    }

    void selectedShapesLineUpOnOneSide() {
        Board board;
        const int a = board.add("rect", 0, 0, 100, 60);
        const int b = board.add("ellipse", 250, 40, 80, 80);
        // A bar stood on its end: it lines up by where it is seen to be.
        const int c = board.add("rect", 400, 100, 100, 20);
        board.setRotation(c, 90);
        const int line = board.add("line", 600, 300, -50, 0);
        const int connector = board.link(a, b);

        // One thing alone has nothing to line up with.
        board.selectOnly(b);
        board.alignSelection("left");
        QCOMPARE(board.find(b)->x, 250.0);

        board.selectAll();
        board.alignSelection("left");
        for (int id : {a, b, c, line})
            QVERIFY(std::abs(board.boundsOf(id).left()) < 1e-9);
        QCOMPARE(board.find(b)->y, 40.0);
        // The connector still joins them where they now are.
        QCOMPARE(board.line(*board.find(connector)).p2(), board.edgePoint(b, 50, 30));

        board.alignSelection("bottom");
        for (int id : {a, b, c, line})
            QVERIFY(std::abs(board.boundsOf(id).bottom() - 300) < 1e-9);
        // The tallest of them, the bar, sets where the top is.
        board.alignSelection("top");
        for (int id : {a, b, c, line})
            QVERIFY(std::abs(board.boundsOf(id).top() - 200) < 1e-9);
        board.alignSelection("right");
        QVERIFY(std::abs(board.boundsOf(b).right() - board.boundsOf(a).right()) < 1e-9);

        // Centered on each other: every middle on the one line, across and
        // then up and down, the turned bar by where it is seen like the rest.
        board.alignSelection("center");
        const double centerX = board.selectionBounds().center().x();
        for (int id : {a, b, c, line})
            QVERIFY(std::abs(board.boundsOf(id).center().x() - centerX) < 1e-9);
        QVERIFY(std::abs(board.boundsOf(a).top() - 200) > 1e-9 || std::abs(board.boundsOf(c).top() - 200) < 1e-9);
        board.alignSelection("middle");
        const double centerY = board.selectionBounds().center().y();
        for (int id : {a, b, c, line})
            QVERIFY(std::abs(board.boundsOf(id).center().y() - centerY) < 1e-9);
        // Spread out: three or more keep their order and the outermost two
        // their places, and the gaps between them become the same.
        {
            Board row;
            const int left = row.add("rect", 0, 0, 100, 50);
            const int mid = row.add("ellipse", 130, 200, 60, 60);
            // Stood on its end, it takes the room it is seen to take.
            const int bar = row.add("rect", 500, 90, 100, 20);
            row.setRotation(bar, 90);
            const int right = row.add("rect", 800, 400, 200, 80);
            row.selectOnly(left);
            row.toggle(right);
            // Two have nothing between them to space.
            row.alignSelection("spreadAcross");
            QCOMPARE(row.find(right)->x, 800.0);
            row.selectAll();
            row.alignSelection("spreadAcross");
            QCOMPARE(row.boundsOf(left).left(), 0.0);
            QCOMPARE(row.boundsOf(right).right(), 1000.0);
            const double gap = row.boundsOf(mid).left() - row.boundsOf(left).right();
            QVERIFY(std::abs(gap - (1000 - 100 - 60 - 20 - 200) / 3.0) < 1e-9);
            QVERIFY(std::abs(row.boundsOf(bar).left() - row.boundsOf(mid).right() - gap) < 1e-9);
            QVERIFY(std::abs(row.boundsOf(right).left() - row.boundsOf(bar).right() - gap) < 1e-9);
            // Up and down was left alone, and one undo takes it all back.
            QCOMPARE(row.find(mid)->y, 200.0);
            row.undo();
            QCOMPARE(row.find(mid)->x, 130.0);

            row.alignSelection("spreadDown");
            QCOMPARE(row.boundsOf(left).top(), 0.0);
            QCOMPARE(row.boundsOf(right).bottom(), 480.0);
            const double fall = row.boundsOf(bar).top() - row.boundsOf(left).bottom();
            QVERIFY(std::abs(row.boundsOf(mid).top() - row.boundsOf(bar).bottom() - fall) < 1e-9);
            QVERIFY(std::abs(row.boundsOf(right).top() - row.boundsOf(mid).bottom() - fall) < 1e-9);
            QCOMPARE(row.find(mid)->x, 130.0);
            // Already even, there is nothing to do and nothing to undo.
            row.alignSelection("spreadDown");
            row.undo();
            QCOMPARE(row.find(mid)->y, 200.0);
        }

        // Centering across left the heights alone, and the other way round.
        QVERIFY(std::abs(board.boundsOf(a).center().x() - centerX) < 1e-9);
        board.undo();
        board.undo();

        // Each alignment is one step back.
        board.undo();
        board.undo();
        board.undo();
        board.undo();
        QCOMPARE(board.find(b)->x, 250.0);
        QCOMPARE(board.find(line)->y, 300.0);
    }

    void aDraggedSelectionCatchesOnWhatItPasses() {
        Board board;
        board.add("rect", 0, 0, 100, 100);
        board.add("rect", 400, 40, 60, 60);
        const int moving = board.add("ellipse", 103, 300, 50, 50);
        QCOMPARE(board.movableBounds(), QRectF(103, 300, 50, 50));

        // Three to the right of the first one's right side: it catches there,
        // and the guide runs down that side from the top of the one to the
        // bottom of the other. Nothing is near it up and down.
        QVariantMap snap = board.snapOffset(103, 300, 50, 50, 6);
        QCOMPARE(snap.value("dx").toDouble(), -3.0);
        QCOMPARE(snap.value("dy").toDouble(), 0.0);
        QVariantList guides = snap.value("guides").toList();
        QCOMPARE(guides.size(), 1);
        QCOMPARE(guides.first().toMap().value("x1").toDouble(), 100.0);
        QCOMPARE(guides.first().toMap().value("x2").toDouble(), 100.0);
        QCOMPARE(guides.first().toMap().value("y1").toDouble(), 0.0);
        QCOMPARE(guides.first().toMap().value("y2").toDouble(), 350.0);

        // Middles catch on middles, and both ways at once: its middle on the
        // first one's across, and on the second one's up and down.
        snap = board.snapOffset(27, 47, 50, 50, 6);
        QCOMPARE(snap.value("dx").toDouble(), -2.0);
        QCOMPARE(snap.value("dy").toDouble(), -2.0);
        // Its top and bottom now also meet... nothing else: one line each way.
        guides = snap.value("guides").toList();
        QCOMPARE(guides.size(), 2);

        // Out of reach of everything, it goes where it is put, with no guides.
        snap = board.snapOffset(200, 300, 50, 50, 6);
        QCOMPARE(snap.value("dx").toDouble(), 0.0);
        QCOMPARE(snap.value("dy").toDouble(), 0.0);
        QVERIFY(snap.value("guides").toList().isEmpty());

        // It never catches on itself or on the rest of what is being moved.
        board.selectAll();
        QVERIFY(board.snapOffset(1, 1, 460, 350, 6).value("guides").toList().isEmpty());
        QVERIFY(board.find(moving));
    }

    void aResizedSideCatchesOnWhatIsAround() {
        Board board;
        board.add("rect", 300, 0, 100, 210);
        board.add("ellipse", 0, 400, 180, 80);
        const int resized = board.add("rect", 0, 0, 160, 100);
        QVERIFY(board.isSelected(resized));

        // Its bottom side, dragged to four short of the tall one's bottom,
        // ends level with it; the guide runs along that line under both.
        QVariantMap snap = board.snapEdges(0, 206, false, true, 6);
        QCOMPARE(snap.value("dy").toDouble(), 4.0);
        QCOMPARE(snap.value("dx").toDouble(), 0.0);
        QVariantList guides = snap.value("guides").toList();
        QCOMPARE(guides.size(), 1);
        QCOMPARE(guides.first().toMap().value("y1").toDouble(), 210.0);
        QCOMPARE(guides.first().toMap().value("x1").toDouble(), 0.0);
        QCOMPARE(guides.first().toMap().value("x2").toDouble(), 400.0);

        // A corner catches both ways at once: on the wide one's right side
        // and on the tall one's middle.
        snap = board.snapEdges(183, 103, true, true, 6);
        QCOMPARE(snap.value("dx").toDouble(), -3.0);
        QCOMPARE(snap.value("dy").toDouble(), 2.0);
        QCOMPARE(snap.value("guides").toList().size(), 2);

        // A side only catches the way it moves, and only within reach.
        snap = board.snapEdges(183, 103, false, true, 6);
        QCOMPARE(snap.value("dx").toDouble(), 0.0);
        QCOMPARE(snap.value("guides").toList().size(), 1);
        QVERIFY(board.snapEdges(240, 150, true, true, 6).value("guides").toList().isEmpty());
    }

    void severalThingsAreSizedTogether() {
        Board board;
        const int box = board.add("rect", 0, 0, 100, 50);
        const int bar = board.add("rect", 200, 0, 100, 20);
        board.setRotation(bar, 90);
        const int line = board.add("line", 0, 100, 100, 0);
        const int words = board.add("text", 200, 100, 40, 20);
        board.setFontSize(words, 20);
        const int connector = board.link(box, bar);
        board.selectAll();
        QCOMPARE(board.groupCount(), 4);
        const QRectF from = board.movableBounds();

        // Twice as wide, as tall as before.
        board.beginScale();
        board.scaleSelectionTo(from.x(), from.y(), from.width() * 2, from.height());
        QCOMPARE(board.find(box)->w, 200.0);
        QCOMPARE(board.find(box)->h, 50.0);
        // The bar stands on its end, so its own width runs up and down and
        // stays; its thickness, across, doubles.
        QCOMPARE(board.find(bar)->w, 100.0);
        QCOMPARE(board.find(bar)->h, 40.0);
        QCOMPARE(board.find(line)->w, 200.0);
        QCOMPARE(board.find(line)->h, 0.0);
        // The box around them is twice as wide, from the same left.
        const QRectF to = board.movableBounds();
        QVERIFY(std::abs(to.left() - from.left()) < 1e-6);
        QVERIFY(std::abs(to.width() - from.width() * 2) < 1e-6);
        // Each step works from where things were, so going back is exact.
        board.scaleSelectionTo(from.x(), from.y(), from.width(), from.height());
        QCOMPARE(board.find(box)->w, 100.0);
        QCOMPARE(board.find(bar)->h, 20.0);
        // Text grows its type, evenly.
        board.scaleSelectionTo(from.x(), from.y(), from.width() * 2, from.height() * 2);
        QCOMPARE(board.find(words)->fontSize, 40);
        QVERIFY(board.find(connector));
    }

    void iconsArePlacedAndKept() {
        Board board;
        QVERIFY(board.iconNames().size() >= 20);
        for (const QString &name : board.iconNames())
            QVERIFY2(!board.iconPath(name).isEmpty(), qPrintable(name));
        QCOMPARE(board.addIcon("unicorn", 0, 0, 64, 64), 0);

        const int heart = board.addIcon("heart", 0, 0, 64, 64);
        QCOMPARE(board.find(heart)->kind, QString("icon"));
        QCOMPARE(board.find(heart)->icon, QString("heart"));
        QVERIFY(board.isSelected(heart));
        // Like any shape: colored, connected, hit inside, sized from its sides.
        board.setSelectionColor("red");
        QCOMPARE(board.find(heart)->color, QString("red"));
        const int box = board.add("rect", 200, 0, 100, 100);
        QVERIFY(board.link(heart, box) > 0);
        QCOMPARE(board.itemAt(32, 32, 0), heart);
        QCOMPARE(board.outlineSide(heart, 64, 32, 4), QString("r"));

        // Kept with the board, copied with the clipboard; an icon this
        // Slate doesn't know is shown as a question rather than as nothing.
        Board again;
        again.load(board.toJson());
        QCOMPARE(again.find(heart)->icon, QString("heart"));
        board.selectOnly(heart);
        board.copy();
        QVERIFY(board.paste(500, 500));
        QCOMPARE(board.items().last().icon, QString("heart"));
        again.load(QJsonObject{{"items", QJsonArray{QJsonObject{{"id", 1}, {"kind", "icon"}, {"icon", "unicorn"},
                                                                {"w", 10}, {"h", 10}}}}});
        QCOMPARE(again.find(1)->icon, QString("question"));
    }

    void framesHoldWhatIsInThem() {
        Board board;
        const int inside = board.add("rect", 0, 0, 100, 100);
        const int line = board.add("line", 150, 150, 50, 0);
        const int outside = board.add("rect", 500, 0, 50, 50);
        const int frame = board.add("frame", -50, -50, 400, 300);
        // Named in turn, upright, and drawn beneath what it holds.
        QCOMPARE(board.find(frame)->text, QString("Frame 1"));
        QCOMPARE(board.items().first().id, frame);
        QCOMPARE(board.itemAt(10, 10, 0), inside);
        QCOMPARE(board.itemAt(300, 200, 0), frame);
        QCOMPARE(board.contents(frame), QSet<int>({inside, line}));
        // Taken hold of by its name, above its top left corner.
        QCOMPARE(board.frameLabelAt(10, -60, 24), frame);
        QCOMPARE(board.frameLabelAt(10, -80, 24), 0);
        // It holds things rather than joins them, and doesn't turn.
        QCOMPARE(board.shapeAt(300, 200, 0), 0);
        QCOMPARE(board.link(frame, outside), 0);
        board.selectOnly(frame);
        board.rotateSelection(15);
        QCOMPARE(board.find(frame)->rotation, 0.0);

        // Dragged, it takes along what was in it as the drag began, and
        // nothing it passes over on the way.
        board.beginMove();
        board.moveSelection(200, 0);
        board.moveSelection(100, 0);
        board.endMove();
        QCOMPARE(board.find(frame)->x, 250.0);
        QCOMPARE(board.find(inside)->x, 300.0);
        QCOMPARE(board.find(line)->x, 450.0);
        QCOMPARE(board.find(outside)->x, 500.0);
        // Now that it lies on the frame, the other shape is in it too.
        QVERIFY(board.contents(frame).contains(outside));
        board.moveSelection(-300, 0);
        QCOMPARE(board.find(outside)->x, 200.0);
        QCOMPARE(board.find(inside)->x, 0.0);

        // A band inside it picks out what is in it, not the frame; a band
        // around it all takes the frame too.
        board.selectInRect(-10, -10, 120, 120, false);
        QCOMPARE(board.selectedId(), inside);
        board.selectInRect(-100, -100, 700, 500, false);
        QVERIFY(board.isSelected(frame));

        // A frame drawn inside another shows over it, whichever came first,
        // and moves over it when it grows past it.
        const int small = board.add("frame", 0, 0, 120, 120);
        QCOMPARE(board.find(small)->text, QString("Frame 2"));
        QCOMPARE(board.items().at(0).id, frame);
        QCOMPARE(board.items().at(1).id, small);
        QCOMPARE(board.itemAt(300, 200, 0), frame);
        QCOMPARE(board.contents(frame).contains(small), true);
        board.setGeometry(small, -100, -100, 800, 600);
        QCOMPARE(board.items().at(0).id, small);
        board.setGeometry(small, 0, 0, 120, 120);
        QCOMPARE(board.items().at(0).id, frame);
        // Sent to the front, a frame still stays behind the shapes, and
        // nothing changed is nothing to undo.
        board.selectOnly(frame);
        const bool couldUndo = board.canUndo();
        board.bringToFront();
        QCOMPARE(board.items().at(0).id, frame);
        QCOMPARE(board.canUndo(), couldUndo);

        // Lined up with something else, it brings what it holds.
        const int other = board.add("ellipse", 800, 400, 50, 50);
        board.selectOnly(frame);
        board.toggle(other);
        board.alignSelection("bottom");
        QCOMPARE(board.find(frame)->y, 150.0);
        QCOMPARE(board.find(inside)->y, 200.0);
        QCOMPARE(board.find(small)->y, 200.0);
        board.undo();
        QCOMPARE(board.find(inside)->y, 0.0);

        // Copied, it comes with its contents, and only the copy of the frame
        // is selected; deleted, they go with it, and undo brings all back.
        const int before = board.count();
        board.selectOnly(frame);
        QVERIFY(board.duplicate(0, 0, false));
        // The frame, the two shapes and the line in it, and the frame inside it.
        QCOMPARE(board.count(), before + 5);
        QCOMPARE(board.selectionCount(), 1);
        QCOMPARE(board.selectedKind(), QString("frame"));
        board.undo();
        board.selectOnly(frame);
        board.removeSelection();
        QCOMPARE(board.count(), 1);
        QCOMPARE(board.items().first().id, other);
        board.undo();
        QCOMPARE(board.count(), before);

        // Kept with the board, behind everything; a turn in the file is left out.
        QJsonObject saved = board.toJson();
        QJsonArray items = saved.value("items").toArray();
        for (int i = 0; i < items.size(); ++i) {
            QJsonObject o = items[i].toObject();
            if (o.value("id").toInt() == frame) {
                o["rotation"] = 30;
                items.removeAt(i);
                items.append(o);
                break;
            }
        }
        saved["items"] = items;
        Board again;
        again.load(saved);
        QCOMPARE(again.items().first().id, frame);
        QCOMPARE(again.find(frame)->rotation, 0.0);
        QCOMPARE(again.find(frame)->text, QString("Frame 1"));
    }

    void shapesComeToTheFrontAndGoToTheBack() {
        Board board;
        const int under = board.add("rect", 0, 0, 100, 100);
        const int middle = board.add("rect", 20, 20, 100, 100);
        const int over = board.add("rect", 40, 40, 100, 100);
        const int connector = board.link(under, over);
        QCOMPARE(board.itemAt(60, 60, 0), over);

        board.selectOnly(under);
        board.bringToFront();
        QCOMPARE(board.itemAt(60, 60, 0), under);
        QCOMPARE(board.items().last().id, under);
        QVERIFY(board.isSelected(under));
        QVERIFY(board.find(connector));
        // Already there: nothing to do, and nothing to undo.
        board.bringToFront();

        board.selectOnly(over);
        board.toggle(under);
        board.sendToBack();
        // The two keep the order they had between them.
        QCOMPARE(board.items().at(0).id, over);
        QCOMPARE(board.items().at(1).id, under);
        QCOMPARE(board.itemAt(60, 60, 0), middle);

        board.undo();
        QCOMPARE(board.itemAt(60, 60, 0), under);
        board.undo();
        QCOMPARE(board.itemAt(60, 60, 0), over);
    }

    void deletingAShapeDeletesItsConnections() {
        Board board;
        const int a = board.add("rect", 0, 0, 100, 100);
        const int b = board.add("ellipse", 300, 0, 100, 100);
        const int c = board.add("triangle", 600, 0, 100, 100);
        board.link(a, b);
        const int kept = board.link(b, c);
        board.selectOnly(a);
        board.removeSelection();
        QCOMPARE(board.count(), 3);
        QVERIFY(board.find(kept));
        QVERIFY(!board.find(a));
        QCOMPARE(board.selectionCount(), 0);
    }

    void undoStepsBackThroughWholeGestures() {
        Board board;
        const int a = board.add("rect", 0, 0, 100, 100);
        // A drag is many small moves and one step to undo.
        board.checkpoint();
        for (int i = 0; i < 10; ++i)
            board.moveSelection(5, 0);
        QCOMPARE(board.find(a)->x, 50.0);
        // A gesture that changed nothing isn't a step.
        board.checkpoint();
        board.undo();
        QCOMPARE(board.find(a)->x, 0.0);
        board.redo();
        QCOMPARE(board.find(a)->x, 50.0);
        board.undo();
        board.undo();
        QCOMPARE(board.count(), 0);
        QVERIFY(!board.canUndo());
        board.redo();
        board.redo();
        QCOMPARE(board.find(a)->x, 50.0);
    }

    void pastedShapesKeepTheirConnections() {
        Board board;
        const int a = board.add("rect", 0, 0, 100, 100);
        const int b = board.add("rect", 200, 0, 100, 100);
        board.link(a, b);
        board.selectAll();
        board.copy();
        QVERIFY(board.paste(1000, 1000));
        QCOMPARE(board.count(), 6);
        QCOMPARE(board.selectionCount(), 2);
        // The copies are centered on the point, and joined to each other.
        QCOMPARE(board.selectionBounds().center(), QPointF(1000, 1000));
        const BoardItem &connector = board.items().last();
        QVERIFY(connector.isConnector());
        QVERIFY(board.isSelected(connector.from) && board.isSelected(connector.to));
        QVERIFY(connector.from != a && connector.to != b);

        QVERIFY(board.duplicate(0, 0, false));
        QCOMPARE(board.count(), 9);
    }

    void colorsAreThemeKeys() {
        Board board;
        const int a = board.add("rect", 0, 0, 100, 100);
        board.setSelectionColor("blue");
        QCOMPARE(board.find(a)->color, QString("blue"));
        // New shapes take the color last picked; anything else is no color.
        QCOMPARE(board.find(board.add("ellipse", 0, 0, 10, 10))->color, QString("blue"));
        board.setSelectionColor("#123456");
        QCOMPARE(board.color(), QString());

        // The menu marks the color of what is selected, not the one new
        // shapes take, and says when the selection has more than one.
        Board marked;
        QSignalSpy shown(&marked, &Board::shownColorChanged);
        const int red = marked.add("rect", 0, 0, 10, 10);
        marked.setSelectionColor("red");
        const int green = marked.add("rect", 20, 0, 10, 10);
        marked.setSelectionColor("green");
        QCOMPARE(marked.color(), QString("green"));
        marked.selectOnly(red);
        QCOMPARE(marked.shownColor(), QString("red"));
        QVERIFY(shown.count() > 0);
        marked.toggle(green);
        QCOMPARE(marked.shownColor(), QString("mixed"));
        marked.setSelectionColor("blue");
        QCOMPARE(marked.shownColor(), QString("blue"));
        // With nothing selected it is the color new shapes will take.
        marked.clearSelection();
        QCOMPARE(marked.shownColor(), QString("blue"));
        marked.setSelectionColor("");
        marked.selectOnly(red);
        QCOMPARE(marked.shownColor(), QString("blue"));
        marked.undo();
        // Undoing the recolor brings the red back, and the menu with it.
        QCOMPARE(marked.shownColor(), QString("red"));

        // A post-it is yellow paper unless it is given another color, and is
        // marked as yellow, never as having none: when it is made, when "no
        // color" is picked for it, and when a board saved before it was
        // stored that way is opened.
        Board notes;
        const int note = notes.add("postit", 0, 0, 100, 100);
        QCOMPARE(notes.find(note)->color, QString("yellow"));
        QCOMPARE(notes.shownColor(), QString("yellow"));
        notes.setSelectionColor("green");
        notes.setSelectionColor("");
        QCOMPARE(notes.find(note)->color, QString("yellow"));
        const int plain = notes.add("rect", 200, 0, 50, 50);
        QCOMPARE(notes.find(plain)->color, QString());
        notes.load(QJsonObject{{"items", QJsonArray{QJsonObject{{"id", 1}, {"kind", "postit"}, {"x", 0}, {"y", 0},
                                                                {"w", 100}, {"h", 100}}}}});
        notes.selectOnly(1);
        QCOMPARE(notes.shownColor(), QString("yellow"));
    }

    void boardsSurviveARestart() {
        QTemporaryDir dir;
        QString first, second;
        {
            Backend backend(dir.path());
            QCOMPARE(backend.boards().size(), 1);
            first = backend.currentId();
            QCOMPARE(backend.currentName(), QString("Board 1"));
            Board *board = backend.board();
            const int a = board->add("rect", 10, 20, 100, 60);
            const int b = board->add("text", 300, 20, 0, 0);
            board->setText(a, "Plan");
            board->setText(b, "Ship it");
            board->link(a, b);
            board->setView(40, 50, 1.5);
            backend.rename(first, "  Roadmap ");

            backend.newBoard();
            second = backend.currentId();
            QCOMPARE(backend.board()->count(), 0);
            backend.board()->add("ellipse", 0, 0, 50, 50);
            backend.open(first);
            QCOMPARE(backend.board()->count(), 3);
        }

        Backend backend(dir.path());
        QCOMPARE(backend.boards().size(), 2);
        // It opens where it was left.
        QCOMPARE(backend.currentId(), first);
        QCOMPARE(backend.currentName(), QString("Roadmap"));
        const Board *board = backend.board();
        QCOMPARE(board->count(), 3);
        QCOMPARE(board->items().at(0).text, QString("Plan"));
        QVERIFY(board->items().at(2).isConnector());
        QVERIFY(board->hasView());
        QCOMPARE(board->viewZoom(), 1.5);
        backend.next();
        QCOMPARE(backend.currentId(), second);
        QCOMPARE(backend.board()->count(), 1);
    }

    void groupedThingsAreOne() {
        Board board;
        QSignalSpy grouping(&board, &Board::groupingChanged);
        const int a = board.add("rect", 0, 0, 100, 100);
        const int b = board.add("ellipse", 200, 50, 50, 50);
        const int c = board.add("rect", 500, 300, 40, 40);
        const int d = board.add("postit", 900, 900, 100, 100);
        const int wire = board.link(a, b);

        // One thing is no group; two are, and a connector is in none.
        board.selectOnly(a);
        QVERIFY(!board.canGroup());
        QVERIFY(!board.canUngroup());
        board.groupSelection();
        QCOMPARE(board.find(a)->group, 0);
        board.toggle(b);
        board.toggle(wire);
        QVERIFY(board.canGroup());
        board.groupSelection();
        const int group = board.find(a)->group;
        QVERIFY(group != 0);
        QCOMPARE(board.find(b)->group, group);
        QCOMPARE(board.find(wire)->group, 0);
        QVERIFY(!board.canGroup());
        QVERIFY(board.canUngroup());
        QVERIFY(grouping.count() > 0);

        // Picking one picks them all: by a click, with Shift, and by a band
        // that touches only one of them. With Shift again they all go.
        board.clearSelection();
        board.selectOnly(b);
        QVERIFY(board.isSelected(a));
        QCOMPARE(board.selectionCount(), 2);
        board.selectOnly(c);
        board.toggle(a);
        QCOMPARE(board.selectionCount(), 3);
        board.toggle(b);
        QCOMPARE(board.selectionCount(), 1);
        QVERIFY(board.isSelected(c));
        board.selectInRect(190, 40, 20, 20, false);
        QVERIFY(board.isSelected(a) && board.isSelected(b));

        // They move as one, and are lined up as the one box around them:
        // nothing in the group shifts against the rest of it.
        board.moveSelection(10, 20);
        QCOMPARE(QPointF(board.find(a)->x, board.find(a)->y), QPointF(10, 20));
        QCOMPARE(QPointF(board.find(b)->x, board.find(b)->y), QPointF(210, 70));
        board.moveSelection(-10, -20);
        // Alone, a group has nothing to line up with.
        QCOMPARE(board.arrangeCount(), 1);
        board.alignSelection("left");
        QCOMPARE(board.find(b)->x, 200.0);
        board.toggle(c);
        QCOMPARE(board.arrangeCount(), 2);
        board.alignSelection("left");
        QCOMPARE(board.find(a)->x, 0.0);
        QCOMPARE(board.find(b)->x, 200.0);
        QCOMPARE(board.find(c)->x, 0.0);
        board.alignSelection("bottom");
        QCOMPARE(board.find(a)->y, 240.0);
        QCOMPARE(board.find(b)->y, 290.0);
        QCOMPARE(board.find(c)->y, 300.0);
        board.undo();
        board.undo();

        // Spaced out, a group takes one place among the others.
        board.selectAll();
        QCOMPARE(board.arrangeCount(), 3);
        board.alignSelection("spreadAcross");
        QCOMPARE(board.find(a)->x, 0.0);
        QCOMPARE(board.find(b)->x, 200.0);
        QCOMPARE(board.find(d)->x, 900.0);
        // The gap on each side of the lone rectangle is the same.
        QVERIFY(std::abs((board.find(c)->x - 250) - (900 - board.find(c)->x - 40)) < 1e-9);
        board.undo();

        // A connected copy grown from one of them is not in the group.
        const int grown = board.linkToNew(a, 400, 400);
        QCOMPARE(board.find(grown)->group, 0);
        board.selectOnly(grown);
        board.removeSelection();

        // A copy of a group is a group of its own.
        board.selectOnly(a);
        QVERIFY(board.duplicate(0, 0, false));
        QCOMPARE(board.selectionCount(), 2);
        int copied = 0;
        for (const BoardItem &item : board.items())
            if (board.isSelected(item.id)) {
                QVERIFY(item.group != 0 && item.group != group);
                QVERIFY(copied == 0 || copied == item.group);
                copied = item.group;
            }
        board.removeSelection();

        // Grouping a group with something else makes one group of it all,
        // and ungrouping lets every one of them go. Each is one step back.
        board.selectOnly(a);
        board.toggle(c);
        QVERIFY(board.canGroup());
        board.groupSelection();
        QCOMPARE(board.arrangeCount(), 1);
        QCOMPARE(board.find(c)->group, board.find(b)->group);
        board.undo();
        QCOMPARE(board.find(c)->group, 0);
        QCOMPARE(board.find(b)->group, group);
        board.selectOnly(a);
        board.ungroupSelection();
        QCOMPARE(board.find(a)->group, 0);
        QCOMPARE(board.find(b)->group, 0);
        board.selectOnly(a);
        QCOMPARE(board.selectionCount(), 1);
        board.undo();
        // Back in the group, the rest of it is selected with it again.
        QCOMPARE(board.find(b)->group, group);
        QVERIFY(board.isSelected(b));

        // It is saved with the board. A group left with one thing in it, by
        // a deletion or in a file, is no group.
        Board again;
        again.load(board.toJson());
        QCOMPARE(again.find(a)->group, again.find(b)->group);
        QVERIFY(again.find(a)->group != 0);
        again.selectOnly(a);
        QCOMPARE(again.selectionCount(), 2);
        // A new group never takes the number of one that is there.
        again.selectOnly(c);
        again.toggle(d);
        again.groupSelection();
        QVERIFY(again.find(c)->group != again.find(a)->group);
        board.removeItem(b);
        QCOMPARE(board.find(a)->group, 0);
        again.load(QJsonObject{{"items", QJsonArray{
            QJsonObject{{"id", 1}, {"kind", "rect"}, {"w", 10}, {"h", 10}, {"group", 7}},
            QJsonObject{{"id", 2}, {"kind", "rect"}, {"w", 10}, {"h", 10}, {"group", 9}},
            QJsonObject{{"id", 3}, {"kind", "rect"}, {"w", 10}, {"h", 10}, {"group", 9}}}}});
        QCOMPARE(again.find(1)->group, 0);
        QCOMPARE(again.find(2)->group, 9);
        again.selectOnly(1);
        again.toggle(2);
        again.groupSelection();
        QVERIFY(again.find(1)->group > 9);
    }

    void connectionsRunStraightOrBend() {
        Board board;
        QSignalSpy shown(&board, &Board::shownRouteChanged);
        const int a = board.add("rect", 0, 0, 100, 100);
        const int b = board.add("rect", 300, 200, 100, 100);
        const int c = board.add("rect", 20, 500, 100, 60);
        const int ab = board.link(a, b);
        // Straight unless told otherwise, from one outline to the other.
        QCOMPARE(board.find(ab)->route, QString());
        QCOMPARE(board.course(*board.find(ab)).size(), 2);
        QCOMPARE(board.shownRoute(), QString());
        const int row = board.items().indexOf(*board.find(ab));
        QVERIFY(board.data(board.index(row), Board::BendsRole).toList().isEmpty());

        // Bent, it leaves the side of the first shape facing the second,
        // level, turns halfway across, and enters the second level too.
        board.selectOnly(ab);
        board.setSelectionRoute("elbow");
        QCOMPARE(board.find(ab)->route, QString("elbow"));
        QCOMPARE(board.shownRoute(), QString("elbow"));
        QVERIFY(shown.count() > 0);
        QVector<QPointF> course = board.course(*board.find(ab));
        QCOMPARE(course.size(), 4);
        QVERIFY(std::abs(course[0].x() - 100) < 6 && std::abs(course[0].y() - 50) < 0.01);
        QVERIFY(std::abs(course[3].x() - 300) < 6 && std::abs(course[3].y() - 250) < 0.01);
        QCOMPARE(course[1].y(), course[0].y());
        QCOMPARE(course[1].x(), course[2].x());
        QCOMPARE(course[2].y(), course[3].y());
        QVERIFY(std::abs(course[1].x() - 200) < 0.01);
        QCOMPARE(board.data(board.index(row), Board::BendsRole).toList().size(), 4);
        // Its ends are where its course starts and stops, and it is hit
        // along its pieces, not on the straight way across.
        QCOMPARE(board.line(*board.find(ab)).p1(), course[0]);
        QCOMPARE(board.line(*board.find(ab)).p2(), course[3]);
        QCOMPARE(board.itemAt(200, 150, 0), ab);
        QCOMPARE(board.itemAt(150, 50, 0), ab);
        QCOMPARE(board.itemAt(250, 250, 0), ab);
        QCOMPARE(board.itemAt(150, 100, 0), 0);
        QCOMPARE(board.boundsOf(ab).top(), 50.0);

        // Shapes further apart one above the other are joined upright.
        board.clearSelection();
        const int ac = board.link(a, c);
        QCOMPARE(board.find(ac)->route, QString("elbow"));
        course = board.course(*board.find(ac));
        QCOMPARE(course.size(), 4);
        QCOMPARE(course[1].x(), course[0].x());
        QCOMPARE(course[1].y(), course[2].y());
        QVERIFY(std::abs(course[0].y() - 100) < 6 && std::abs(course[3].y() - 500) < 6);
        // Lined up, there is nothing to turn for.
        board.setGeometry(c, 0, 500, 100, 60);
        QCOMPARE(board.course(*board.find(ac)).size(), 2);
        // A shape that moves takes its bends with it.
        QSignalSpy moved(&board, &QAbstractItemModel::dataChanged);
        board.setGeometry(c, 300, 500, 100, 60);
        bool told = false;
        for (const auto &signal : moved)
            told = told || (signal.at(0).value<QModelIndex>().row() == board.items().indexOf(*board.find(ac))
                            && signal.at(2).value<QList<int>>().contains(Board::BendsRole));
        QVERIFY(told);
        QCOMPARE(board.course(*board.find(ac)).size(), 4);

        // The menu says when the selection is of both kinds; it is saved
        // as it is, and anything unknown runs straight. Undo takes it back.
        board.selectOnly(ab);
        board.setSelectionRoute("");
        board.toggle(ac);
        QCOMPARE(board.shownRoute(), QString("mixed"));
        Board again;
        again.load(board.toJson());
        QCOMPARE(again.find(ab)->route, QString());
        QCOMPARE(again.find(ac)->route, QString("elbow"));
        QJsonObject saved = board.toJson();
        QJsonArray items = saved.value("items").toArray();
        for (int i = 0; i < items.size(); ++i) {
            QJsonObject item = items[i].toObject();
            if (item.value("id").toInt() == ab)
                QVERIFY(!item.contains("route"));
            if (item.value("id").toInt() == ac)
                item["route"] = "wiggly";
            items[i] = item;
        }
        saved["items"] = items;
        again.load(saved);
        QCOMPARE(again.find(ac)->route, QString());
        board.undo();
        QCOMPARE(board.find(ab)->route, QString("elbow"));
    }

    void lockedThingsStayAsTheyAre() {
        Board board;
        const int frame = board.add("frame", -50, -50, 600, 400);
        const int picture = board.add("rect", 0, 0, 200, 100);
        const int note = board.add("postit", 300, 0, 100, 100);
        const int far = board.add("ellipse", 800, 0, 100, 100);
        const int wire = board.link(picture, far);
        board.selectOnly(picture);
        board.setSelectionColor("");
        board.setSelectionStroke("");

        // Locked, it is still selected, and says so.
        board.toggleLock();
        QVERIFY(board.find(picture)->locked);
        QVERIFY(board.selectionLocked());
        QCOMPARE(board.selectionCount(), 1);
        QVERIFY(board.data(board.index(board.items().indexOf(*board.find(picture))), Board::LockedRole).toBool());
        const BoardItem before = *board.find(picture);

        // Nothing changes it: moving, sizing, turning, coloring, writing,
        // ordering, grouping, lining up, or deleting.
        board.moveSelection(40, 40);
        board.beginScale();
        board.scaleSelectionTo(0, 0, 400, 400);
        board.setGeometry(picture, 5, 5, 50, 50);
        board.rotateSelection(15);
        board.setRotation(picture, 30);
        board.setSelectionColor("blue");
        board.setSelectionStroke("dashed");
        board.setText(picture, "Moved");
        board.bringToFront();
        board.alignSelection("left");
        board.removeSelection();
        QCOMPARE(*board.find(picture), before);
        QCOMPARE(board.outlineSide(picture, 200, 50, 4), QString());
        // What is picked still becomes what new shapes take.
        QCOMPARE(board.shownColor(), QString());
        board.clearSelection();
        QCOMPARE(board.add("rect", 0, 600, 10, 10) > 0, true);
        QCOMPARE(board.find(board.items().last().id)->color, QString("blue"));
        board.undo();
        board.setSelectionColor("");
        board.setSelectionStroke("");

        // Select all and a band leave it out, and so does a selection it
        // would only be part of; connections to it work as ever.
        board.selectAll();
        QVERIFY(!board.isSelected(picture));
        QVERIFY(!board.selectionLocked());
        board.selectInRect(-10, -10, 450, 150, false);
        QVERIFY(!board.isSelected(picture));
        QVERIFY(board.isSelected(note));
        board.toggle(picture);
        QVERIFY(!board.isSelected(picture));
        QVERIFY(board.find(wire));
        QVERIFY(board.link(note, picture));

        // The frame it is in moves and goes without it.
        board.selectOnly(frame);
        board.moveSelection(10, 0);
        QCOMPARE(board.find(picture)->x, 0.0);
        QCOMPARE(board.find(note)->x, 310.0);
        board.beginMove();
        board.moveSelection(10, 0);
        board.endMove();
        QCOMPARE(board.find(picture)->x, 0.0);

        // A copy is not locked; the lock is saved; one undo takes it off.
        board.selectOnly(picture);
        QVERIFY(board.duplicate(0, 0, false));
        QVERIFY(!board.find(board.selectedId())->locked);
        Board again;
        again.load(board.toJson());
        QVERIFY(again.find(picture)->locked);
        QVERIFY(!again.find(note)->locked);
        board.selectOnly(frame);
        board.removeSelection();
        QVERIFY(board.find(picture));
        QVERIFY(!board.find(note));
        board.undo();

        // Locking several that are partly locked locks them all; again
        // unlocks them all. A connection is never locked.
        board.selectOnly(note);
        board.toggle(wire);
        board.toggleLock();
        QVERIFY(board.find(note)->locked);
        QVERIFY(!board.find(wire)->locked);
        board.selectOnly(picture);
        board.toggleLock();
        QVERIFY(!board.find(picture)->locked);
        QVERIFY(!board.selectionLocked());
        board.moveSelection(5, 0);
        QCOMPARE(board.find(picture)->x, 5.0);
        board.undo();
        board.undo();
        QVERIFY(board.find(picture)->locked);
    }

    void templatesArriveReadyToPlace() {
        Board board;
        const int mine = board.add("rect", 0, 0, 10, 10);
        for (const QString &name : Board::templateNames()) {
            const int before = board.count();
            QVERIFY2(board.insertTemplate(name, 1000, 2000), qPrintable(name));
            // All of it is selected, centred where it was asked for, and
            // nothing that was there before is part of it.
            QVERIFY(board.count() > before);
            QVERIFY(!board.isSelected(mine));
            // Its connections aren't selected; they follow their shapes.
            int connectors = 0;
            for (const BoardItem &item : board.items())
                connectors += item.isConnector();
            QCOMPARE(board.selectionCount(), board.count() - before - connectors);
            const QRectF placed = board.movableBounds();
            QVERIFY2(std::abs(placed.center().x() - 1000) < 1 && std::abs(placed.center().y() - 2000) < 1,
                     qPrintable(name));
            // One undo takes it away again.
            board.undo();
            QCOMPARE(board.count(), before);
        }
        QVERIFY(!board.insertTemplate("retrospective", 0, 0));

        // What each holds: Kanban three columns with a card in each, the
        // flowchart five steps joined at right angles with a labelled yes
        // and no, the mind map an idea with four thoughts, and the matrix
        // and SWOT four named frames.
        auto kinds = [&](const QString &name) {
            Board fresh;
            fresh.insertTemplate(name, 0, 0);
            QMap<QString, int> count;
            for (const BoardItem &item : fresh.items())
                count[item.kind] += 1;
            return std::make_pair(count, fresh.items());
        };
        auto [kanban, kanbanItems] = kinds("kanban");
        QCOMPARE(kanban.value("frame"), 3);
        QCOMPARE(kanban.value("postit"), 3);
        QStringList columns;
        for (const BoardItem &item : kanbanItems)
            if (item.isFrame())
                columns << item.text;
        QCOMPARE(columns, (QStringList{"To do", "Doing", "Done"}));
        auto [flow, flowItems] = kinds("flowchart");
        QCOMPARE(flow.value("connector"), 5);
        QCOMPARE(flow.value("rhombus"), 1);
        QStringList answers;
        for (const BoardItem &item : flowItems)
            if (item.isConnector()) {
                QCOMPARE(item.route, QString("elbow"));
                if (!item.text.isEmpty())
                    answers << item.text;
            }
        answers.sort();
        QCOMPARE(answers, (QStringList{"No", "Yes"}));
        auto [mind, mindItems] = kinds("mindmap");
        QCOMPARE(mind.value("connector"), 4);
        QCOMPARE(mind.value("ellipse"), 1);
        for (const BoardItem &item : mindItems)
            if (item.isConnector())
                QCOMPARE(item.arrow, QString("none"));
        QCOMPARE(kinds("matrix").first.value("frame"), 4);
        QCOMPARE(kinds("swot").first.value("frame"), 4);
    }

    void connectionsCarryALabel() {
        Board board;
        const int a = board.add("rect", 0, 0, 100, 100);
        const int b = board.add("rect", 400, 0, 100, 100);
        const int wire = board.link(a, b);
        // It sits halfway between the outlines, and is hit there even
        // away from the line, as far as its words reach.
        QVERIFY(board.labelBox(*board.find(wire)).isEmpty());
        QCOMPARE(board.itemAt(250, 58, 0), 0);
        board.setText(wire, "Approved and shipped");
        QCOMPARE(board.find(wire)->text, QString("Approved and shipped"));
        const QPointF middle = board.labelPoint(*board.find(wire));
        QVERIFY(std::abs(middle.x() - 250) < 0.01 && std::abs(middle.y() - 50) < 0.01);
        const QRectF box = board.labelBox(*board.find(wire));
        QVERIFY(box.contains(middle));
        QVERIFY(box.width() <= Board::labelWidth + 12);
        QVERIFY(box.height() > 12);
        QCOMPARE(board.itemAt(box.left() + 2, box.bottom() - 2, 0), wire);
        // Bent, it is halfway along the way it runs: on the upright piece
        // between two shapes level with each other's corners.
        const int c = board.add("rect", 400, 400, 100, 100);
        const int bent = board.link(a, c);
        board.selectOnly(bent);
        board.setSelectionRoute("elbow");
        const QVector<QPointF> course = board.course(*board.find(bent));
        QCOMPARE(course.size(), 4);
        const QPointF half = board.labelPoint(*board.find(bent));
        QVERIFY(std::abs(half.x() - course[1].x()) < 0.01);
        QVERIFY(std::abs(half.y() - (course[1].y() + course[2].y()) / 2) < 0.01);
        // It moves with the connection, is saved with it, and a line still
        // takes no words.
        QSignalSpy moved(&board, &QAbstractItemModel::dataChanged);
        board.setGeometry(b, 400, 100, 100, 100);
        bool told = false;
        for (const auto &signal : moved)
            told = told || signal.at(2).value<QList<int>>().contains(Board::LabelAtRole);
        QVERIFY(told);
        Board again;
        again.load(board.toJson());
        QCOMPARE(again.find(wire)->text, QString("Approved and shipped"));
        const int line = board.add("line", 0, 600, 100, 0);
        board.setText(line, "No");
        QCOMPARE(board.find(line)->text, QString());
        board.setSelectionRoute("");
    }

    void connectionsPointEitherWayOrNeither() {
        Board board;
        QSignalSpy shown(&board, &Board::shownArrowChanged);
        const int a = board.add("rect", 0, 0, 100, 100);
        const int b = board.add("rect", 300, 0, 100, 100);
        const int c = board.add("rect", 600, 0, 100, 100);
        // A connection points at what it was drawn to, unless told otherwise.
        const int first = board.link(a, b);
        QCOMPARE(board.find(first)->arrow, QString());
        QCOMPARE(board.shownArrow(), QString());
        QVERIFY(!board.connectorSelected());

        board.selectOnly(first);
        QVERIFY(board.connectorSelected());
        board.setSelectionArrow("start");
        QCOMPARE(board.find(first)->arrow, QString("start"));
        QCOMPARE(board.shownArrow(), QString("start"));
        QVERIFY(shown.count() > 0);
        QCOMPARE(board.data(board.index(board.items().indexOf(*board.find(first))), Board::ArrowRole).toString(),
                 QString("start"));
        // Where it runs between is left alone: only the arrow changes ends.
        QCOMPARE(board.find(first)->from, a);
        QCOMPARE(board.find(first)->to, b);

        // The next connection takes what was picked last, drawn to a shape
        // or to a new one; shapes are not touched by it.
        const int second = board.link(b, c);
        QCOMPARE(board.find(second)->arrow, QString("start"));
        board.clearSelection();
        board.setSelectionArrow("none");
        QCOMPARE(board.find(first)->arrow, QString("start"));
        const int grown = board.linkToNew(c, 900, 50);
        int third = 0;
        for (const BoardItem &item : board.items())
            if (item.isConnector() && item.to == grown)
                third = item.id;
        QCOMPARE(board.find(third)->arrow, QString("none"));
        QCOMPARE(board.find(grown)->arrow, QString());

        // The menu marks what is selected, and says when there is more than
        // one; anything unknown is the arrow at the end, and one undo takes
        // a change back.
        board.selectOnly(first);
        QCOMPARE(board.shownArrow(), QString("start"));
        board.toggle(third);
        QCOMPARE(board.shownArrow(), QString("mixed"));
        board.setSelectionArrow("sideways");
        QCOMPARE(board.find(first)->arrow, QString());
        QCOMPARE(board.find(third)->arrow, QString());
        QCOMPARE(board.find(second)->arrow, QString("start"));
        board.undo();
        QCOMPARE(board.find(first)->arrow, QString("start"));
        QCOMPARE(board.find(third)->arrow, QString("none"));

        // It is saved with the board, left out for the arrow at the end,
        // and never kept on anything but a connection.
        const QJsonObject saved = board.toJson();
        Board again;
        again.load(saved);
        QCOMPARE(again.find(first)->arrow, QString("start"));
        QCOMPARE(again.find(third)->arrow, QString("none"));
        again.load(QJsonObject{{"items", QJsonArray{
            QJsonObject{{"id", 1}, {"kind", "rect"}, {"w", 10}, {"h", 10}, {"arrow", "none"}},
            QJsonObject{{"id", 2}, {"kind", "rect"}, {"x", 50}, {"w", 10}, {"h", 10}},
            QJsonObject{{"id", 3}, {"kind", "connector"}, {"from", 1}, {"to", 2}, {"arrow", "sideways"}},
            QJsonObject{{"id", 4}, {"kind", "connector"}, {"from", 2}, {"to", 1}, {"arrow", "none"}}}}});
        QCOMPARE(again.find(1)->arrow, QString());
        QCOMPARE(again.find(3)->arrow, QString());
        QCOMPARE(again.find(4)->arrow, QString("none"));
        QVERIFY(!again.toJson().value("items").toArray().at(2).toObject().contains("arrow"));
    }

    void outlinesAreSolidDashedOrDotted() {
        Board board;
        QSignalSpy shown(&board, &Board::shownStrokeChanged);
        const int box = board.add("rect", 0, 0, 100, 100);
        QCOMPARE(board.find(box)->stroke, QString());
        board.setSelectionStroke("dashed");
        QCOMPARE(board.find(box)->stroke, QString("dashed"));
        QCOMPARE(board.shownStroke(), QString("dashed"));
        QVERIFY(shown.count() > 0);
        // It is told to the window, which draws it.
        QCOMPARE(board.data(board.index(0), Board::StrokeRole).toString(), QString("dashed"));

        // New shapes and lines take the style last picked; what has no
        // outline to style never does.
        const int line = board.add("line", 0, 200, 100, 0);
        QCOMPARE(board.find(line)->stroke, QString("dashed"));
        const int note = board.add("postit", 200, 0, 100, 100);
        const int frame = board.add("frame", 400, 0, 100, 100);
        const int words = board.add("text", 600, 0, 100, 30);
        board.selectAll();
        board.setSelectionStroke("dotted");
        for (int id : {box, line, frame})
            QCOMPARE(board.find(id)->stroke, QString("dotted"));
        for (int id : {note, words})
            QCOMPARE(board.find(id)->stroke, QString());

        // A connection is styled like a line, once it is selected; a new
        // one starts out solid whatever was picked last.
        const int wire = board.link(box, note);
        QCOMPARE(board.find(wire)->stroke, QString());
        board.selectOnly(wire);
        QCOMPARE(board.shownStroke(), QString());
        board.setSelectionStroke("dashed");
        QCOMPARE(board.find(wire)->stroke, QString("dashed"));
        QCOMPARE(board.find(box)->stroke, QString("dotted"));
        QCOMPARE(board.data(board.index(board.items().indexOf(*board.find(wire))), Board::StrokeRole).toString(),
                 QString("dashed"));
        board.selectAll();
        board.setSelectionStroke("dotted");
        QCOMPARE(board.find(wire)->stroke, QString("dotted"));

        // Anything else is solid, and one undo takes a change back.
        board.setSelectionStroke("wavy");
        QCOMPARE(board.find(box)->stroke, QString());
        board.undo();
        QCOMPARE(board.find(box)->stroke, QString("dotted"));

        // The menu marks the style of what is selected, says when there is
        // more than one, and looks only at what has an outline to style.
        board.selectOnly(line);
        board.setSelectionStroke("dashed");
        QCOMPARE(board.shownStroke(), QString("dashed"));
        board.toggle(box);
        QCOMPARE(board.shownStroke(), QString("mixed"));
        board.selectOnly(box);
        board.toggle(note);
        QCOMPARE(board.shownStroke(), QString("dotted"));

        // It is saved with the board, left out when solid, and a style this
        // Slate doesn't know, or one on a thing that has none, opens as solid.
        const QJsonObject saved = board.toJson();
        Board again;
        again.load(saved);
        QCOMPARE(again.find(box)->stroke, QString("dotted"));
        QCOMPARE(again.find(line)->stroke, QString("dashed"));
        for (const auto &value : saved.value("items").toArray())
            if (value.toObject().value("id").toInt() == note)
                QVERIFY(!value.toObject().contains("stroke"));
        again.load(QJsonObject{{"items", QJsonArray{
            QJsonObject{{"id", 1}, {"kind", "rect"}, {"w", 10}, {"h", 10}, {"stroke", "wavy"}},
            QJsonObject{{"id", 2}, {"kind", "postit"}, {"w", 10}, {"h", 10}, {"stroke", "dashed"}},
            QJsonObject{{"id", 3}, {"kind", "ellipse"}, {"w", 10}, {"h", 10}, {"stroke", "dotted"}}}}});
        QCOMPARE(again.find(1)->stroke, QString());
        QCOMPARE(again.find(2)->stroke, QString());
        QCOMPARE(again.find(3)->stroke, QString("dotted"));
    }

    void aBoardIsSavedAsPdfAndSvg() {
        QTemporaryDir dir, downloads;
        Backend backend(dir.path());
        backend.setExportDirectory(downloads.path());
        backend.rename(backend.currentId(), "Road/map");
        Board *board = backend.board();
        const QVariantMap colors{{"blue", QColor("#7aa2f7")}, {"yellow", QColor("#e0af68")}};
        auto save = [&](const QString &format) {
            return backend.exportBoard(format, colors, QColor("#0e0e10"), QColor("#e6e6e9"), false, 6);
        };

        // There is nothing to save of an empty board.
        QVERIFY(!save("pdf").value("ok").toBool());
        QVERIFY(QDir(downloads.path()).isEmpty());

        const int plan = board->add("rect", 0, 0, 160, 100);
        board->setText(plan, "Plan");
        board->setSelectionColor("blue");
        const int note = board->add("postit", 300, 0, 150, 150);
        board->setText(note, "Call Pat");
        board->setRotation(note, 12);
        board->add("ellipse", 0, 300, 120, 120);
        board->add("triangle", 300, 300, 120, 110);
        board->setText(board->add("rhombus", 500, 450, 160, 100), "Decide");
        board->setText(board->add("arrow", 700, 450, 160, 80), "Next");
        board->add("line", 0, 500, 200, 40);
        const int words = board->add("text", 300, 500, 90, 30);
        board->setText(words, "Loose words");
        board->setText(board->link(plan, note), "Rings");
        board->addIcon("star", 500, 300, 64, 64);
        const QVariantMap photo = backend.importImage(
            QUrl::fromLocalFile(pictureAt(downloads.path() + "/../photo.png", 40, 30)));
        QVERIFY(board->addImage(photo.value("name").toString(), 700, 300, 80, 60));

        // Named after the board, with what a file name can't hold taken out.
        QVariantMap result = save("pdf");
        QVERIFY(result.value("ok").toBool());
        QCOMPARE(result.value("path").toString(), downloads.path() + "/Road-map.pdf");
        QFile pdf(result.value("path").toString());
        QVERIFY(pdf.open(QIODevice::ReadOnly));
        QVERIFY(pdf.readAll().startsWith("%PDF"));

        result = save("svg");
        QVERIFY(result.value("ok").toBool());
        QFile svg(result.value("path").toString());
        QVERIFY(svg.open(QIODevice::ReadOnly));
        const QByteArray drawing = svg.readAll();
        QVERIFY(drawing.contains("<svg"));
        // The words are in it as words, and the shape's color as its color.
        QVERIFY(drawing.contains("Plan"));
        QVERIFY(drawing.contains("Call Pat"));
        QVERIFY(drawing.contains("Loose words"));
        // A connection's label is in it too.
        QVERIFY(drawing.contains("Rings"));
        QVERIFY(drawing.toLower().contains("#7aa2f7"));
        // The picture is in the file itself.
        QCOMPARE(drawing.count("<image"), 1);
        QVERIFY(!drawing.contains("stroke-dasharray"));

        // A second export never writes over the first, and a dashed outline
        // is dashed in the file too.
        board->selectOnly(plan);
        board->setSelectionStroke("dashed");
        // An image whose file is gone is saved as its empty box.
        QVERIFY(board->addImage(QString(40, 'a') + ".png", 700, 100, 80, 60));
        result = save("svg");
        QCOMPARE(result.value("path").toString(), downloads.path() + "/Road-map 2.svg");
        QVERIFY(QFile::exists(downloads.path() + "/Road-map.svg"));
        QFile dashed(result.value("path").toString());
        QVERIFY(dashed.open(QIODevice::ReadOnly));
        const QByteArray second = dashed.readAll();
        QVERIFY(second.contains("stroke-dasharray"));
        QCOMPARE(second.count("<image"), 1);

        // Only what it can write, and only where it can: otherwise it says
        // so and leaves nothing behind.
        QVERIFY(!save("png").value("ok").toBool());
        QVERIFY(QFile::setPermissions(downloads.path(), QFile::ReadOwner | QFile::ExeOwner));
        result = save("pdf");
        QVERIFY(!result.value("ok").toBool());
        QVERIFY(QFile::setPermissions(downloads.path(), QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        QVERIFY(!QFile::exists(result.value("path").toString()));
        QCOMPARE(QDir(downloads.path()).entryList(QDir::Files).size(), 3);
    }

    void imagesAreKeptWithTheBoards() {
        QTemporaryDir dir, pictures;
        const QString folder = dir.path() + "/boards/images";
        const QString photo = pictureAt(pictures.path() + "/photo.png", 100, 60);
        QVERIFY(!photo.isEmpty());
        QString name;
        {
            Backend backend(dir.path() + "/boards");
            Board *board = backend.board();
            QCOMPARE(backend.imageFolder(), QUrl::fromLocalFile(folder).toString());

            // Slate takes its own copy, named after what is in the file,
            // and says how large the picture is.
            const QVariantMap image = backend.importImage(QUrl::fromLocalFile(photo));
            QVERIFY(image.value("ok").toBool());
            name = image.value("name").toString();
            QVERIFY(Board::isImageName(name));
            QVERIFY(name.endsWith(".png"));
            QCOMPARE(image.value("width").toInt(), 100);
            QCOMPARE(image.value("height").toInt(), 60);
            QVERIFY(QFile::exists(folder + "/" + name));
            // The original is left as it was, and can go.
            QVERIFY(QFile::remove(photo));
            QVERIFY(QFile::exists(folder + "/" + name));

            // The same picture under another name is kept once; what a
            // file is called does not make it one kind of image or another.
            const QString again = pictureAt(pictures.path() + "/again.png", 100, 60);
            QVERIFY(QFile::rename(again, pictures.path() + "/again.jpg"));
            QCOMPARE(backend.importImage(QUrl::fromLocalFile(pictures.path() + "/again.jpg")).value("name").toString(),
                     name);
            QCOMPARE(QDir(folder).entryList(QDir::Files).size(), 1);

            // A drawing is an image too.
            QFile drawing(pictures.path() + "/drawing.svg");
            QVERIFY(drawing.open(QIODevice::WriteOnly));
            drawing.write("<svg xmlns='http://www.w3.org/2000/svg' width='40' height='20'>"
                          "<rect width='40' height='20' fill='blue'/></svg>");
            drawing.close();
            const QVariantMap drawn = backend.importImage(QUrl::fromLocalFile(drawing.fileName()));
            QVERIFY(drawn.value("ok").toBool());
            QVERIFY(drawn.value("name").toString().endsWith(".svg"));
            QCOMPARE(drawn.value("width").toInt(), 40);

            // What is no image is not taken, and is named so the window
            // can say which file it was.
            QFile notes(pictures.path() + "/notes.png");
            QVERIFY(notes.open(QIODevice::WriteOnly));
            notes.write("Not a picture at all");
            notes.close();
            const QVariantMap unread = backend.importImage(QUrl::fromLocalFile(notes.fileName()));
            QVERIFY(!unread.value("ok").toBool());
            QCOMPARE(unread.value("file").toString(), QString("notes.png"));
            QVERIFY(!backend.importImage(QUrl::fromLocalFile(pictures.path() + "/missing.png")).value("ok").toBool());
            QCOMPARE(QDir(folder).entryList(QDir::Files).size(), 2);

            // On the board it is a shape like the others: it is hit in its
            // box, turned, grouped, and connected to. It takes no color
            // and no border of the board's.
            board->setSelectionColor("blue");
            board->setSelectionStroke("dashed");
            const int placed = board->addImage(name, 10, 20, 100, 60);
            QVERIFY(placed);
            QCOMPARE(board->find(placed)->kind, QString("image"));
            QCOMPARE(board->find(placed)->image, name);
            QCOMPARE(board->find(placed)->color, QString());
            QCOMPARE(board->find(placed)->stroke, QString());
            QCOMPARE(board->itemAt(60, 50, 0), placed);
            const int box = board->add("rect", 300, 20, 100, 60);
            QVERIFY(board->link(placed, box));
            board->setRotation(placed, 30);
            QCOMPARE(board->find(placed)->rotation, 30.0);
            // A board can't be made to show a file from anywhere else.
            QCOMPARE(board->addImage("../../secret.png", 0, 0, 10, 10), 0);
            QCOMPARE(board->addImage("photo.png", 0, 0, 10, 10), 0);
            QVERIFY(backend.save());
        }
        {
            // It is there when the board is opened again, and the picture
            // no board shows any more has been cleared away.
            Backend backend(dir.path() + "/boards");
            Board *board = backend.board();
            int placed = 0;
            for (int id = 1; id < 10 && !placed; ++id)
                if (board->find(id) && board->find(id)->kind == QLatin1String("image"))
                    placed = id;
            QVERIFY(placed);
            QCOMPARE(board->find(placed)->image, name);
            QCOMPARE(QDir(folder).entryList(QDir::Files), QStringList{name});

            // Taken off the board, its file stays for undo to bring back...
            board->removeItem(placed);
            QVERIFY(backend.save());
            QVERIFY(QFile::exists(folder + "/" + name));

            // The file dialog's answer is passed on to the window.
            FakePicker picker;
            backend.setFilePicker(&picker);
            QSignalSpy chosen(&backend, &Backend::imagesChosen);
            QSignalSpy failed(&backend, &Backend::pickFailed);
            backend.pickImages();
            QCOMPARE(picker.asked, 1);
            emit picker.imagesSelected({QUrl::fromLocalFile("/a.png"), QUrl::fromLocalFile("/b.png")});
            QCOMPARE(chosen.size(), 1);
            QCOMPARE(chosen.first().first().toList().size(), 2);
            emit picker.failed();
            QCOMPARE(failed.size(), 1);
        }
        // ...until Slate is next started.
        Backend backend(dir.path() + "/boards");
        QVERIFY(!QFile::exists(folder + "/" + name));

        // A board that can't be read may still need its images, so none
        // are cleared away while there is one.
        const QVariantMap kept = backend.importImage(QUrl::fromLocalFile(pictureAt(pictures.path() + "/kept.png", 8, 8)));
        QVERIFY(kept.value("ok").toBool());
        QFile broken(dir.path() + "/boards/broken.json");
        QVERIFY(broken.open(QIODevice::WriteOnly));
        broken.write("{ not a board");
        broken.close();
        Backend later(dir.path() + "/boards");
        QVERIFY(QFile::exists(folder + "/" + kept.value("name").toString()));
    }

    void deletingTheLastBoardLeavesAnEmptyOne() {
        QTemporaryDir dir;
        Backend backend(dir.path());
        const QString first = backend.currentId();
        backend.board()->add("rect", 0, 0, 10, 10);
        backend.remove(first);
        QCOMPARE(backend.boards().size(), 1);
        QVERIFY(backend.currentId() != first);
        QCOMPARE(backend.board()->count(), 0);
        QVERIFY(!QFile::exists(dir.path() + "/" + first + ".json"));
    }

    void aFileThatIsNotABoardIsLeftAlone() {
        QTemporaryDir dir;
        QVERIFY(write(dir.path() + "/notes.json", "not json at all"));
        Backend backend(dir.path());
        QCOMPARE(backend.boards().size(), 1);
        QVERIFY(backend.currentId() != QString("notes"));
        backend.save();
        QFile file(dir.path() + "/notes.json");
        QVERIFY(file.open(QIODevice::ReadOnly));
        QCOMPARE(file.readAll(), QByteArray("not json at all"));
    }

    void aFailedSaveIsReported() {
        QTemporaryDir dir;
        Backend backend(dir.path());
        QCOMPARE(backend.saveError(), QString());
        // No temp file can be written beside the board, so the save fails
        // rather than rewriting the board in place.
        QVERIFY(QFile::setPermissions(dir.path(), QFile::ReadOwner | QFile::ExeOwner));
        backend.board()->add("rect", 0, 0, 10, 10);
        QVERIFY(!backend.save());
        QVERIFY(backend.saveError().endsWith(backend.currentId() + ".json"));
        QVERIFY(QFile::setPermissions(dir.path(), QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        QVERIFY(backend.save());
        QCOMPARE(backend.saveError(), QString());
    }

    void themeFallsBack() {
        QTemporaryDir dir;
        Theme theme(dir.path());
        QCOMPARE(theme.accent(), QColor("#FFD60A"));
        QCOMPARE(theme.accentForeground(), QColor("black"));
        QVERIFY(!theme.light());
        QCOMPARE(theme.radius(), 0);
    }

    void themeReadsThePalette() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("theme"));
        QVERIFY(write(dir.path() + "/theme/colors.toml", "mode = \"light\"\n"
                                                         "theme_type = \"dark\"\n"
                                                         "accent = \"#112233\"\n"
                                                         "bg = #fafafa # paper\n"
                                                         "foreground = '#202020'\n"
                                                         "color1 = \"#aa0000\"\n"));

        Theme theme(dir.path());
        QCOMPARE(theme.accent(), QColor("#112233"));
        QCOMPARE(theme.accentForeground(), QColor("white"));
        QCOMPARE(theme.background(), QColor("#fafafa"));
        QCOMPARE(theme.foreground(), QColor("#202020"));
        QCOMPARE(theme.colors().value("red").value<QColor>(), QColor("#aa0000"));
        QVERIFY(theme.light());
    }

    void themeAsksHyprlandAgainOnlyWhenItReloads() {
        // The fake Hyprland lives outside the theme directory, whose changes
        // the Theme also follows.
        QTemporaryDir dir, hypr;
        const QString command = fakeHyprctl(hypr.path());
        QVERIFY(write(hypr.filePath("response.json"), "{\"int\":4}"));
        QLocalServer events;
        QVERIFY(events.listen(hypr.filePath("events.sock")));

        // Once on start, and once more when the event socket connects.
        Theme theme(dir.path(), nullptr, command, events.fullServerName());
        QTRY_VERIFY(events.hasPendingConnections());
        QLocalSocket *hyprland = events.nextPendingConnection();
        QTRY_COMPARE(lines(hypr.filePath("calls")), 2);
        QTRY_COMPARE(theme.radius(), 4);

        // The second call has counted itself before it reads its answer; let
        // it finish, or it reads the answer meant for the third.
        QTest::qWait(200);
        QVERIFY(write(hypr.filePath("response.json"), "{\"int\":10}"));
        QTest::qWait(300);
        QCOMPARE(lines(hypr.filePath("calls")), 2);
        // Events arrive in pieces; only a whole configreloaded line counts.
        hyprland->write("activewindow>>kitty,~\nconfigrel");
        hyprland->flush();
        QTest::qWait(100);
        QCOMPARE(lines(hypr.filePath("calls")), 2);
        hyprland->write("oaded>>\n");
        QTRY_COMPARE(theme.radius(), 10);
        QCOMPARE(lines(hypr.filePath("calls")), 3);
    }

    void themeReachesHyprlandOnceItListens() {
        QTemporaryDir dir, hypr;
        const QString command = fakeHyprctl(hypr.path());
        QVERIFY(write(hypr.filePath("response.json"), "{\"int\":4}"));
        Theme theme(dir.path(), nullptr, command, hypr.filePath("events.sock"));
        QTRY_COMPARE(theme.radius(), 4);

        QVERIFY(write(hypr.filePath("response.json"), "{\"int\":8}"));
        QLocalServer events;
        QVERIFY(events.listen(hypr.filePath("events.sock")));
        QTRY_VERIFY_WITH_TIMEOUT(events.hasPendingConnections(), 5000);
        QTRY_COMPARE(theme.radius(), 8);
    }

    void themeFollowsTheTouchpadScrollFactor() {
        QTemporaryDir dir, hypr;
        const QString command = fakeHyprctl(hypr.path());
        // Without Hyprland's answer the board pans one to one.
        QVERIFY(write(hypr.filePath("response.json"), ""));
        {
            Theme theme(dir.path());
            QCOMPARE(theme.scrollFactor(), 1.0);
        }
        // hyprctl --batch answers one object per line, with blank lines between.
        QVERIFY(write(hypr.filePath("response.json"),
                      "{\"option\": \"decoration:rounding\", \"int\": 6, \"set\": true }\n\n\n"
                      "{\"option\": \"input:touchpad:scroll_factor\", \"float\": 0.400000, \"set\": true }\n"));
        Theme theme(dir.path(), nullptr, command, hypr.filePath("events.sock"));
        QTRY_COMPARE(theme.radius(), 6);
        QCOMPARE(theme.scrollFactor(), 0.4);
    }

    void translatorFallsBackToEnglish() {
        QTemporaryDir dir;
        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.language(), QString("en"));
        QVERIFY(translator.translate("Main", "Save").isNull());
    }

    void translatorFollowsTheLanguageFile() {
        QTemporaryDir dir;
        QVERIFY(write(dir.path() + "/language", "pt-BR\n"));
        QVERIFY(write(dir.path() + "/pt.json", R"({"Save": "Guardar", "Open": "Abrir"})"));
        QVERIFY(write(dir.path() + "/pt-BR.json", R"({"Save": "Salvar"})"));

        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.language(), QString("pt-BR"));
        QCOMPARE(translator.translate("Main", "Save"), QString("Salvar"));
        QCOMPARE(translator.translate("Main", "Open"), QString("Abrir"));
        QVERIFY(translator.translate("Main", "Quit").isNull());
    }

    void translatorSeesAFirstPick() {
        // Before the first pick there is no ~/.config/omarchy to watch.
        QTemporaryDir dir;
        QVERIFY(write(dir.path() + "/da.json", R"({"Save": "Gem"})"));
        Translator translator(dir.path() + "/omarchy/language", dir.path());
        QVERIFY(QDir(dir.path()).mkpath("omarchy"));
        QVERIFY(write(dir.path() + "/omarchy/language", "da\n"));
        QTRY_COMPARE(translator.translate("Main", "Save"), QString("Gem"));
    }

    void translatorPicksPluralForms() {
        QTemporaryDir dir;
        QVERIFY(write(dir.path() + "/language", "ru\n"));
        QVERIFY(write(dir.path() + "/en.json", R"({"%n clips": {"one": "%n clip", "other": "%n clips"},
                                                   "%n files": {"one": "%n file", "other": "%n files"}})"));
        QVERIFY(write(dir.path() + "/ru.json", R"({"%n clips": {"one": "%n клип", "few": "%n клипа", "many": "%n клипов", "other": "%n клипа"}})"));

        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.translate("Main", "%n clips", nullptr, 21), QString("%n клип"));
        QCOMPARE(translator.translate("Main", "%n clips", nullptr, 22), QString("%n клипа"));
        QCOMPARE(translator.translate("Main", "%n clips", nullptr, 25), QString("%n клипов"));
        // An untranslated counted string falls back to English, with English rules.
        QCOMPARE(translator.translate("Main", "%n files", nullptr, 21), QString("%n files"));
    }

    void englishCatalogListsEveryString() {
        // en.json is what translators work from: every text the sources
        // translate is in it, as itself or, when counted, as its English
        // plural forms, and nothing else is.
        const QString sources = QFileInfo(QFINDTESTDATA("../src/Main.qml")).absolutePath();
        QStringList problems;
        const QMap<QString, bool> used = translatables(sources, &problems);
        const QJsonObject english = readCatalog(sources + "/i18n/en.json");
        for (auto it = used.begin(); it != used.end(); ++it) {
            const QJsonValue value = english.value(it.key());
            if (value.isUndefined())
                problems << "missing from en.json: " + it.key();
            else if (it.value() && (value.toObject().keys() != QStringList{"one", "other"}
                                    || value.toObject().value("other").toString() != it.key()))
                problems << "counted, so needs its one and other forms: " + it.key();
            else if (!it.value() && value.toString() != it.key())
                problems << "should be itself: " + it.key();
        }
        for (const QString &key : english.keys())
            if (!used.contains(key))
                problems << "in en.json but no source translates it: " + key;
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join('\n')));
    }

    void catalogsMatchTheEnglishOne() {
        // A catalog may lack a string (it shows in English meanwhile), but what
        // it has translates something in en.json, with the same placeholders,
        // and a counted string has every form its language uses.
        const QString folder = QFileInfo(QFINDTESTDATA("../src/i18n/en.json")).absolutePath();
        const QJsonObject english = readCatalog(folder + "/en.json");
        QStringList problems;
        for (const QFileInfo &file : QDir(folder).entryInfoList({"*.json"}, QDir::Files)) {
            const QString code = file.completeBaseName();
            const QJsonObject catalog = readCatalog(file.filePath());
            if (catalog.isEmpty())
                problems << code + ": not a JSON object, or empty";
            // Some languages reach a form only at a million ("many" in French).
            QSet<QString> categories{"other", Translator::pluralCategory(code, 1000000)};
            for (long long n = 0; n <= 1000; ++n)
                categories << Translator::pluralCategory(code, n);
            for (auto it = catalog.begin(); it != catalog.end(); ++it) {
                const QString where = code + ": " + it.key() + ": ";
                const QJsonValue source = english.value(it.key());
                if (source.isUndefined()) {
                    problems << where + "not in en.json";
                } else if (source.isString()) {
                    if (!it.value().isString() || it.value().toString().isEmpty())
                        problems << where + "needs a translation";
                    else if (placeholders(it.value().toString()) != placeholders(it.key()))
                        problems << where + "has other placeholders than the English";
                } else {
                    const QJsonObject forms = it.value().toObject();
                    const QStringList wanted = placeholders(source.toObject().value("other").toString());
                    for (const QString &category : categories)
                        if (forms.value(category).toString().isEmpty())
                            problems << where + "needs its " + category + " form";
                    // A form other than "other" may say its number in words.
                    for (auto form = forms.begin(); form != forms.end(); ++form) {
                        const QStringList has = placeholders(form.value().toString());
                        QStringList needed = wanted;
                        if (form.key() != "other")
                            needed.removeIf([&](const QString &p) { return p.endsWith('n') && !has.contains(p); });
                        if (has != needed)
                            problems << where + form.key() + " has other placeholders than the English";
                    }
                }
            }
        }
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join('\n')));
    }

    void windowDrawsConnectsAndMoves() {
        // A temp language, theme, and board folder, so the test never
        // depends on the desktop's or touches the user's boards.
        QTemporaryDir dir;
        Translator translator(dir.path() + "/language");
        QCoreApplication::installTranslator(&translator);
        Theme theme(dir.path());
        Backend backend(dir.path() + "/boards");
        backend.setExportDirectory(dir.path() + "/downloads");
        Board *board = backend.board();
        DotGrid::registerType();
        PinchPan::registerType();

        QQmlApplicationEngine engine;
        QStringList warnings;
        connect(&engine, &QQmlEngine::warnings, this, [&](const QList<QQmlError> &errors) {
            for (const auto &error : errors)
                warnings << error.toString();
        });
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.rootContext()->setContextProperty("board", board);
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
        QVERIFY(window);
        QVERIFY(QTest::qWaitForWindowExposed(window));
        window->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(window));

        auto *view = window->findChild<QQuickItem *>("view");
        QVERIFY(view);
        auto drag = [&](QPoint from, QPoint to) {
            QTest::mousePress(window, Qt::LeftButton, {}, from);
            for (int i = 1; i <= 5; ++i)
                QTest::mouseMove(window, from + (to - from) * i / 5);
            QTest::mouseRelease(window, Qt::LeftButton, {}, to);
        };
        auto type = [&](const char *text) {
            for (const char *c = text; *c; ++c)
                QTest::keyClick(window, *c);
        };
        // A new board has its origin in the middle of the window.
        const QPointF origin(view->property("camX").toDouble(), view->property("camY").toDouble());
        QCOMPARE(origin, QPointF(window->width() / 2.0, window->height() / 2.0));
        auto world = [&](QPoint p) { return QPointF(p) - origin; };
        QVERIFY(window->findChild<QQuickItem *>("hint")->isVisible());

        // R, then a drag, draws a rectangle and goes back to selecting.
        QTest::keyClick(window, Qt::Key_R);
        QCOMPARE(view->property("tool").toString(), QString("rect"));
        drag({100, 100}, {260, 200});
        QCOMPARE(board->count(), 1);
        QCOMPARE(view->property("tool").toString(), QString("select"));
        const BoardItem rect = board->items().at(0);
        QCOMPARE(rect.kind, QString("rect"));
        QCOMPARE(QRectF(rect.x, rect.y, rect.w, rect.h), QRectF(world({100, 100}), QSizeF(160, 100)));
        QVERIFY(!window->findChild<QQuickItem *>("hint")->isVisible());

        // Over a side of the selected shape the pointer says it can be
        // resized that way; inside it and away from it, it is the arrow.
        auto cursorAt = [&](QPoint p) {
            QTest::mouseMove(window, p);
            QTest::qWait(20);
            return window->cursor().shape();
        };
        QCOMPARE(cursorAt({260, 150}), Qt::SizeHorCursor);
        QCOMPARE(cursorAt({100, 170}), Qt::SizeHorCursor);
        QCOMPARE(cursorAt({180, 100}), Qt::SizeVerCursor);
        QCOMPARE(cursorAt({180, 200}), Qt::SizeVerCursor);
        // The corners point along their diagonals.
        QCOMPARE(cursorAt({97, 97}), Qt::SizeFDiagCursor);
        QCOMPARE(cursorAt({263, 203}), Qt::SizeFDiagCursor);
        QCOMPARE(cursorAt({263, 97}), Qt::SizeBDiagCursor);
        QCOMPARE(cursorAt({97, 203}), Qt::SizeBDiagCursor);
        // With Alt held, a handle turns the shape, and the pointer says so.
        // It changes as the key goes down, with the mouse where it is.
        QCOMPARE(cursorAt({263, 97}), Qt::SizeBDiagCursor);
        QTest::keyPress(window, Qt::Key_Alt);
        QTRY_COMPARE(window->cursor().shape(), Qt::OpenHandCursor);
        QTest::keyRelease(window, Qt::Key_Alt);
        QTRY_COMPARE(window->cursor().shape(), Qt::SizeBDiagCursor);
        QCOMPARE(cursorAt({180, 73}), Qt::ArrowCursor);
        QCOMPARE(cursorAt({180, 150}), Qt::ArrowCursor);
        QCOMPARE(cursorAt({400, 300}), Qt::ArrowCursor);
        // Turned an eighth, a side moves along a diagonal and says so.
        board->setRotation(rect.id, 45);
        const QPointF turnedSide = QPointF(180, 150) + QPointF(80, 0) * std::cos(M_PI / 4) + QPointF(0, 80) * std::sin(M_PI / 4);
        QCOMPARE(cursorAt(turnedSide.toPoint()), Qt::SizeFDiagCursor);
        // The dots that connections are drawn from turn with the shape: the
        // one off the middle of its top is now up and to the right.
        cursorAt({180, 150});
        QVariantList dots = view->property("dotList").toList();
        QCOMPARE(dots.size(), 4);
        const double reach = (50 + 16) * std::sin(M_PI / 4);
        QVERIFY(std::abs(dots.at(0).toPointF().x() - (180 + reach)) < 0.01);
        QVERIFY(std::abs(dots.at(0).toPointF().y() - (150 - reach)) < 0.01);
        // They sit straight out from the handles in the middle of the sides.
        const QVariantList handles = view->property("handleList").toList();
        for (const QVariant &dot : dots) {
            bool beside = false;
            for (const QVariant &handle : handles) {
                const QVariantMap h = handle.toMap();
                beside = beside || (h.contains("edge") && std::abs(std::hypot(h.value("x").toDouble() - dot.toPointF().x(),
                                                                              h.value("y").toDouble() - dot.toPointF().y()) - 13) < 0.01);
            }
            QVERIFY(beside);
        }
        board->setRotation(rect.id, 0);
        cursorAt({180, 151});
        dots = view->property("dotList").toList();
        QCOMPARE(dots.at(0).toPointF(), QPointF(180, 84));

                // A selected shape shows where it can be taken hold of: its four
        // corners and the middle of its four sides, and nothing else.
        QCOMPARE(view->property("handleList").toList().size(), 8);
        // The handle in the middle of the right side, a little outside it,
        // moves that side by exactly as far as it is dragged.
        QCOMPARE(cursorAt({263, 150}), Qt::SizeHorCursor);
        drag({263, 150}, {283, 150});
        QCOMPARE(board->find(rect.id)->w, 180.0);
        QCOMPARE(board->find(rect.id)->h, 100.0);
        QCOMPARE(board->find(rect.id)->x, rect.x);
        drag({180, 203}, {180, 213});
        QCOMPARE(board->find(rect.id)->h, 110.0);
        QCOMPARE(board->find(rect.id)->w, 180.0);
        QTest::keySequence(window, QKeySequence::Undo);
        QTest::keySequence(window, QKeySequence::Undo);
        QCOMPARE(board->find(rect.id)->w, 160.0);
        QCOMPARE(board->find(rect.id)->h, 100.0);

        // A side of the selected shape drags that side alone: the right one
        // out and back, the width with it and nothing else.
        drag({260, 150}, {300, 150});
        QCOMPARE(board->find(rect.id)->w, 200.0);
        QCOMPARE(board->find(rect.id)->h, 100.0);
        QCOMPARE(board->find(rect.id)->x, rect.x);
        drag({300, 150}, {260, 160});
        QCOMPARE(board->find(rect.id)->w, 160.0);
        // The top one moves the top and leaves the bottom where it was.
        drag({180, 100}, {180, 80});
        QCOMPARE(board->find(rect.id)->y, rect.y - 20);
        QCOMPARE(board->find(rect.id)->h, 120.0);
        QCOMPARE(board->find(rect.id)->w, 160.0);
        QTest::keySequence(window, QKeySequence::Undo);
        QCOMPARE(QRectF(board->find(rect.id)->x, board->find(rect.id)->y, board->find(rect.id)->w,
                        board->find(rect.id)->h), QRectF(world({100, 100}), QSizeF(160, 100)));
        // Inside the shape, a drag still moves it.
        drag({180, 150}, {190, 150});
        QCOMPARE(board->find(rect.id)->x, rect.x + 10);
        QCOMPARE(board->find(rect.id)->w, 160.0);
        QTest::keySequence(window, QKeySequence::Undo);
        QCOMPARE(board->find(rect.id)->x, rect.x);

        // A shape needn't be selected first: its outline shows the resize
        // pointer, and a drag from it selects the shape and resizes it.
        board->clearSelection();
        QCOMPARE(cursorAt({260, 150}), Qt::SizeHorCursor);
        QCOMPARE(cursorAt({180, 200}), Qt::SizeVerCursor);
        QCOMPARE(cursorAt({180, 150}), Qt::ArrowCursor);
        drag({260, 150}, {280, 150});
        QCOMPARE(board->selectedId(), rect.id);
        QCOMPARE(board->find(rect.id)->w, 180.0);
        QCOMPARE(board->find(rect.id)->x, rect.x);
        QTest::keySequence(window, QKeySequence::Undo);
        QCOMPARE(board->find(rect.id)->w, 160.0);

        // O and a click drops a circle around the pointer.
        QTest::keyClick(window, Qt::Key_O);
        QTest::mouseClick(window, Qt::LeftButton, {}, {500, 150});
        QCOMPARE(board->count(), 2);
        const BoardItem circle = board->items().at(1);
        QCOMPARE(circle.kind, QString("ellipse"));
        QCOMPARE(QPointF(circle.x + circle.w / 2, circle.y + circle.h / 2), world({500, 150}));

        // A circle is resized from its outline, not from the corners of the
        // box around it, where there is nothing to take hold of.
        board->clearSelection();
        QCOMPARE(cursorAt({560, 150}), Qt::SizeHorCursor);
        QCOMPARE(cursorAt({500, 90}), Qt::SizeVerCursor);
        QCOMPARE(cursorAt({500, 150}), Qt::ArrowCursor);
        QCOMPARE(cursorAt({556, 94}), Qt::ArrowCursor);
        QCOMPARE(board->outlineSide(circle.id, circle.x + circle.w, circle.y + circle.h / 2, 7), QString("r"));

        // Resizing catches too: the rectangle's bottom, dragged to within a
        // pixel of the circle's, ends level with it, and a guide shows it.
        QTest::mouseClick(window, Qt::LeftButton, {}, {180, 150});
        QCOMPARE(board->selectedId(), rect.id);
        QTest::mousePress(window, Qt::LeftButton, {}, {180, 203});
        for (int i = 1; i <= 4; ++i)
            QTest::mouseMove(window, QPoint(180, 203 + 2 * i));
        QTest::mouseMove(window, QPoint(180, 214));
        QCOMPARE(board->find(rect.id)->h, 110.0);
        QCOMPARE(board->boundsOf(rect.id).bottom(), board->boundsOf(circle.id).bottom());
        QCOMPARE(view->property("guides").toList().size(), 1);
        // Out of reach it goes where it is put, and the guide goes.
        QTest::mouseMove(window, QPoint(180, 230));
        QCOMPARE(board->find(rect.id)->h, 127.0);
        QVERIFY(view->property("guides").toList().isEmpty());
        QTest::mouseMove(window, QPoint(180, 212));
        QTest::mouseRelease(window, Qt::LeftButton, {}, {180, 212});
        QCOMPARE(board->find(rect.id)->h, 110.0);
        QVERIFY(view->property("guides").toList().isEmpty());
        QTest::keySequence(window, QKeySequence::Undo);
        QCOMPARE(board->find(rect.id)->h, 100.0);
        board->clearSelection();

        // T is the triangle, and T again is text.
        QTest::keyClick(window, Qt::Key_T);
        QCOMPARE(view->property("tool").toString(), QString("triangle"));
        QTest::keyClick(window, Qt::Key_T);
        QCOMPARE(view->property("tool").toString(), QString("text"));
        QTest::keyClick(window, Qt::Key_L);
        drag({100, 400}, {300, 450});
        QCOMPARE(board->items().at(2).kind, QString("line"));
        QCOMPARE(board->items().at(2).w, 200.0);

        // With Shift held a line keeps straight: level, upright, or on a
        // diagonal, whichever is nearest, and the angle shows as it is drawn.
        // QTest's moves carry no modifiers, so these are sent by hand.
        auto shiftDrag = [&](QPoint from, const QList<QPoint> &path, std::function<void()> during = {}) {
            QTest::mousePress(window, Qt::LeftButton, Qt::ShiftModifier, from);
            for (const QPoint &to : path) {
                QMouseEvent move(QEvent::MouseMove, to, to, window->mapToGlobal(to), Qt::NoButton, Qt::LeftButton,
                                 Qt::ShiftModifier);
                QCoreApplication::sendEvent(window, &move);
            }
            if (during)
                during();
            QTest::mouseRelease(window, Qt::LeftButton, Qt::ShiftModifier, path.last());
        };
        auto *lineAngle = window->findChild<QQuickItem *>("angleLabel");
        QTest::keyClick(window, Qt::Key_L);
        shiftDrag({100, 500}, {{140, 505}, {200, 507}, {300, 512}}, [&] {
            QVERIFY(lineAngle->isVisible());
            QCOMPARE(lineAngle->property("text").toString(), QString("0°"));
        });
        const BoardItem level = board->items().last();
        QCOMPARE(level.kind, QString("line"));
        QCOMPARE(level.w, 200.0);
        QCOMPARE(level.h, 0.0);
        QVERIFY(!lineAngle->isVisible());
        QTest::keyClick(window, Qt::Key_L);
        shiftDrag({600, 500}, {{610, 480}, {630, 430}, {650, 420}});
        const BoardItem diagonal = board->items().last();
        QVERIFY(std::abs(diagonal.w + diagonal.h) < 1e-9);
        QVERIFY(diagonal.w > 60);
        // Its end, dragged with Shift, keeps it straight too: now upright.
        const QPoint diagonalEnd = (QPointF(diagonal.x + diagonal.w, diagonal.y + diagonal.h) + origin).toPoint();
        shiftDrag(diagonalEnd, {diagonalEnd + QPoint(5, -10), diagonalEnd + QPoint(-60, -40),
                                diagonalEnd + QPoint(-63, -60)});
        QVERIFY(std::abs(board->find(diagonal.id)->w) < 1e-9);
        QVERIFY(board->find(diagonal.id)->h < -100);
        // Shift keeps a shape's proportions as it is resized. From a corner
        // the way the pointer went furthest sets the size: half as wide
        // again, so half as tall again, from the same top left.
        QTest::mouseClick(window, Qt::LeftButton, {}, {180, 150});
        QCOMPARE(board->selectedId(), rect.id);
        shiftDrag({263, 203}, {{280, 205}, {320, 210}, {343, 213}});
        QCOMPARE(board->find(rect.id)->w, 240.0);
        QCOMPARE(board->find(rect.id)->h, 150.0);
        QCOMPARE(board->find(rect.id)->x, rect.x);
        QCOMPARE(board->find(rect.id)->y, rect.y);
        QTest::keySequence(window, QKeySequence::Undo);
        // From a side, the other way grows with it, evenly about the middle.
        shiftDrag({263, 150}, {{280, 150}, {320, 151}, {343, 150}});
        QCOMPARE(board->find(rect.id)->w, 240.0);
        QCOMPARE(board->find(rect.id)->h, 150.0);
        QCOMPARE(board->find(rect.id)->x, rect.x);
        QCOMPARE(board->find(rect.id)->y, rect.y - 25);
        QTest::keySequence(window, QKeySequence::Undo);
        QCOMPARE(board->find(rect.id)->w, 160.0);
        QCOMPARE(board->find(rect.id)->h, 100.0);

        // Several shapes selected are sized together by the box around them:
        // the rectangle and the circle, half as large again from the box's
        // top left, each where it was within the box, and one step to undo.
        QTest::mouseClick(window, Qt::LeftButton, Qt::ShiftModifier, {500, 150});
        QCOMPARE(board->groupCount(), 2);
        QCOMPARE(view->property("handleList").toList().size(), 8);
        QVERIFY(window->findChild<QQuickItem *>("groupBox")->isVisible());
        const BoardItem round = *board->find(circle.id);
        QTest::mousePress(window, Qt::LeftButton, {}, {563, 213});
        for (const QPoint &p : {QPoint(600, 225), QPoint(700, 250), QPoint(793, 273)})
            QTest::mouseMove(window, p);
        QTest::mouseRelease(window, Qt::LeftButton, {}, {793, 273});
        QCOMPARE(board->find(rect.id)->w, 240.0);
        QCOMPARE(board->find(rect.id)->h, 150.0);
        QCOMPARE(board->find(rect.id)->x, rect.x);
        QCOMPARE(board->find(rect.id)->y, round.y + (rect.y - round.y) * 1.5);
        QCOMPARE(board->find(circle.id)->w, 180.0);
        QCOMPARE(board->find(circle.id)->x, rect.x + (round.x - rect.x) * 1.5);
        QCOMPARE(board->find(circle.id)->y, round.y);
        QCOMPARE(board->groupCount(), 2);
        // Moving them together is as before.
        drag({300, 200}, {320, 200});
        QCOMPARE(board->find(rect.id)->x, rect.x + 20);
        QCOMPARE(board->find(rect.id)->w, 240.0);
        QTest::keySequence(window, QKeySequence::Undo);
        QTest::keySequence(window, QKeySequence::Undo);
        QCOMPARE(board->find(rect.id)->w, 160.0);
        QCOMPARE(board->find(circle.id)->x, round.x);
        board->clearSelection();

        // Without Shift it goes where it is put.
        QTest::keyClick(window, Qt::Key_L);
        drag({100, 560}, {300, 571});
        QCOMPARE(board->items().last().h, 11.0);
        for (int i = 0; i < 4; ++i)
            QTest::keySequence(window, QKeySequence::Undo);
        QCOMPARE(board->count(), 3);

        // C, then a drag from one shape to the other, connects them.
        QTest::keyClick(window, Qt::Key_C);
        drag({180, 150}, {500, 150});
        QCOMPARE(board->count(), 4);
        const BoardItem connector = board->items().at(3);
        QVERIFY(connector.isConnector());
        QCOMPARE(connector.from, rect.id);
        QCOMPARE(connector.to, circle.id);
        const QLineF before = board->line(connector);

        // Dragging the circle moves it, and the connection stays on it.
        QTest::keyClick(window, Qt::Key_Escape);
        drag({500, 150}, {500, 300});
        QCOMPARE(board->find(circle.id)->y, circle.y + 150);
        const QLineF after = board->line(*board->find(connector.id));
        QVERIFY(after.p2().y() > before.p2().y() + 100);
        QCOMPARE(board->selectedId(), circle.id);

        // One undo puts the whole drag back.
        QTest::keySequence(window, QKeySequence::Undo);
        QCOMPARE(board->find(circle.id)->y, circle.y);

        // Dragged to nearly level with the rectangle, the circle catches on
        // it: let go four pixels low, it sits exactly level, and where it was
        // put the other way. A guide shows while it is held there.
        QTest::mousePress(window, Qt::LeftButton, {}, {500, 150});
        for (int i = 1; i <= 5; ++i)
            QTest::mouseMove(window, QPoint(500 - 8 * i, 150 + 6 * i));
        QTest::mouseMove(window, QPoint(460, 154));
        QCOMPARE(board->find(circle.id)->y, circle.y);
        QCOMPARE(board->find(circle.id)->x, circle.x - 40);
        QVERIFY(view->property("guides").toList().size() >= 1);
        QTest::mouseRelease(window, Qt::LeftButton, {}, {460, 154});
        QVERIFY(view->property("guides").toList().isEmpty());
        QTest::keySequence(window, QKeySequence::Undo);
        QCOMPARE(board->find(circle.id)->x, circle.x);

        // Enter writes on the selected shape; the keys go to the text, not
        // to the shortcuts.
        QTest::mouseClick(window, Qt::LeftButton, {}, {180, 150});
        QCOMPARE(board->selectedId(), rect.id);
        QTest::keyClick(window, Qt::Key_Return);
        QTRY_VERIFY(view->property("editing").toBool());
        type("roq");
        QTest::keyClick(window, Qt::Key_Return);
        QVERIFY(!view->property("editing").toBool());
        QCOMPARE(board->find(rect.id)->text, QString("roq"));
        QCOMPARE(board->count(), 4);

        // A color key paints the selection.
        QTest::keyClick(window, Qt::Key_7);
        QCOMPARE(board->find(rect.id)->color, QString("blue"));

        // Text is measured by the window and dropped when left empty.
        QTest::keyClick(window, Qt::Key_X);
        QTest::mouseClick(window, Qt::LeftButton, {}, {700, 500});
        QTRY_VERIFY(view->property("editing").toBool());
        QCOMPARE(board->count(), 5);
        type("hello");
        QTest::keyClick(window, Qt::Key_Escape);
        QCOMPARE(board->items().last().text, QString("hello"));
        QTRY_VERIFY(board->items().last().w > 20);

        // Clicked, text is selected and its color marked; recolored while it
        // is being written, the words being typed change color with it.
        const int words = board->items().last().id;
        QTest::keyClick(window, Qt::Key_Escape);
        QTest::mouseClick(window, Qt::LeftButton, {}, {710, 500});
        QCOMPARE(board->selectedId(), words);
        QCOMPARE(board->shownColor(), board->find(words)->color);
        board->setSelectionColor("orange");
        QCOMPARE(board->shownColor(), QString("orange"));
        QTest::mouseDClick(window, Qt::LeftButton, {}, {710, 500});
        QTRY_VERIFY(view->property("editing").toBool());
        auto *editor = view->findChild<QQuickItem *>("editor");
        QCOMPARE(editor->property("color").value<QColor>(), theme.colors().value("orange").value<QColor>());
        board->setSelectionColor("cyan");
        QCOMPARE(editor->property("color").value<QColor>(), theme.colors().value("cyan").value<QColor>());
        QTest::keyClick(window, Qt::Key_Escape);
        QCOMPARE(board->find(words)->color, QString("cyan"));
        board->setSelectionColor("");
        QTest::mouseDClick(window, Qt::LeftButton, {}, {900, 300});
        QTRY_VERIFY(view->property("editing").toBool());
        QCOMPARE(board->count(), 6);
        QTest::keyClick(window, Qt::Key_Escape);
        QCOMPARE(board->count(), 5);

        // The wheel zooms on the pointer: what is under it stays under it.
        const QPointF under(300, 200);
        const QPointF anchored = (under - origin) / view->property("zoom").toDouble();
        QWheelEvent wheel(under, window->mapToGlobal(under), {}, {0, 120}, Qt::NoButton, Qt::NoModifier,
                          Qt::NoScrollPhase, false);
        QCoreApplication::sendEvent(window, &wheel);
        QTRY_COMPARE(view->property("zoom").toDouble(), 1.25);
        const QPointF moved(view->property("camX").toDouble(), view->property("camY").toDouble());
        QVERIFY(std::abs(((under - moved) / 1.25 - anchored).manhattanLength()) < 0.01);
        QTest::keyClick(window, Qt::Key_0);
        QTRY_COMPARE(view->property("zoom").toDouble(), 1.0);

        // Two fingers on a touchpad pan the canvas by exactly what they moved.
        const QPointF rest(view->property("camX").toDouble(), view->property("camY").toDouble());
        for (int i = 0; i < 5; ++i) {
            QWheelEvent pan(under, window->mapToGlobal(under), {6, -4}, {72, -48}, Qt::NoButton, Qt::NoModifier,
                            Qt::ScrollUpdate, false);
            QCoreApplication::sendEvent(window, &pan);
        }
        QCOMPARE(QPointF(view->property("camX").toDouble(), view->property("camY").toDouble()),
                 rest + QPointF(30, -20));

        // A slow stroke moves less than a pixel per event, so it arrives with
        // no pixel delta but an angle delta. It still pans, by that fraction
        // of a pixel, and never zooms.
        for (int i = 0; i < 3; ++i) {
            QWheelEvent slow(under, window->mapToGlobal(under), {}, {0, 6}, Qt::NoButton, Qt::NoModifier,
                             Qt::ScrollUpdate, false);
            QCoreApplication::sendEvent(window, &slow);
        }
        QCOMPARE(view->property("zoom").toDouble(), 1.0);
        QCOMPARE(QPointF(view->property("camX").toDouble(), view->property("camY").toDouble()),
                 rest + QPointF(30, -18.5));

        // Fingers that stopped before they left leave the board where it is,
        // on a whole pixel.
        QTest::qWait(150);
        QWheelEvent end(under, window->mapToGlobal(under), {}, {}, Qt::NoButton, Qt::NoModifier, Qt::ScrollEnd,
                        false);
        QCoreApplication::sendEvent(window, &end);
        QVERIFY(!view->property("gliding").toBool());
        QCOMPARE(view->property("zoom").toDouble(), 1.0);
        const QPointF settled(view->property("camX").toDouble(), view->property("camY").toDouble());
        QCOMPARE(settled.x(), std::round(settled.x()));
        QCOMPARE(settled.y(), std::round(settled.y()));
        QVERIFY((settled - (rest + QPointF(30, -18.5))).manhattanLength() <= 1.0);

        // Fingers lifted mid-stroke let the board glide on the way it was
        // going, and it comes to rest by itself.
        QWheelEvent begin(under, window->mapToGlobal(under), {}, {}, Qt::NoButton, Qt::NoModifier,
                          Qt::ScrollBegin, false);
        QCoreApplication::sendEvent(window, &begin);
        for (int i = 0; i < 5; ++i) {
            QWheelEvent fast(under, window->mapToGlobal(under), {20, 0}, {240, 0}, Qt::NoButton, Qt::NoModifier,
                             Qt::ScrollUpdate, false);
            QCoreApplication::sendEvent(window, &fast);
            QTest::qWait(10);
        }
        const double lifted = view->property("camX").toDouble();
        QCOMPARE(lifted, settled.x() + 100);
        QWheelEvent lift(under, window->mapToGlobal(under), {}, {}, Qt::NoButton, Qt::NoModifier, Qt::ScrollEnd,
                         false);
        QCoreApplication::sendEvent(window, &lift);
        QVERIFY(view->property("gliding").toBool());
        QTRY_VERIFY_WITH_TIMEOUT(!view->property("gliding").toBool(), 5000);
        QVERIFY(view->property("camX").toDouble() > lifted + 50);
        QCOMPARE(view->property("camY").toDouble(), settled.y());

        // A press stops a glide where it is.
        QCoreApplication::sendEvent(window, &begin);
        for (int i = 0; i < 5; ++i) {
            QWheelEvent fast(under, window->mapToGlobal(under), {20, 0}, {240, 0}, Qt::NoButton, Qt::NoModifier,
                             Qt::ScrollUpdate, false);
            QCoreApplication::sendEvent(window, &fast);
            QTest::qWait(10);
        }
        QCoreApplication::sendEvent(window, &lift);
        QVERIFY(view->property("gliding").toBool());
        QTest::mousePress(window, Qt::MiddleButton, {}, {1100, 650});
        QVERIFY(!view->property("gliding").toBool());
        QTest::mouseRelease(window, Qt::MiddleButton, {}, {1100, 650});

        // Two fingers the touchpad took for a pinch still pan as they move,
        // and zoom on the pointer as they spread.
        const QPointF prePinch(view->property("camX").toDouble(), view->property("camY").toDouble());
        const QPointingDevice *pad = QPointingDevice::primaryPointingDevice();
        const QPointF global = window->mapToGlobal(under);
        QNativeGestureEvent pinchBegin(Qt::BeginNativeGesture, pad, 2, under, under, global, 0, {});
        QCoreApplication::sendEvent(window, &pinchBegin);
        QNativeGestureEvent pinchPan(Qt::PanNativeGesture, pad, 2, under, under, global, 0, {12, -7});
        QCoreApplication::sendEvent(window, &pinchPan);
        QCOMPARE(QPointF(view->property("camX").toDouble(), view->property("camY").toDouble()),
                 prePinch + QPointF(12, -7));
        QCOMPARE(view->property("zoom").toDouble(), 1.0);
        // The movement may also come along with the zoom, and counts the same.
        QNativeGestureEvent pinchMove(Qt::ZoomNativeGesture, pad, 2, under, under, global, 0, {4, 3});
        QCoreApplication::sendEvent(window, &pinchMove);
        QCOMPARE(QPointF(view->property("camX").toDouble(), view->property("camY").toDouble()),
                 prePinch + QPointF(16, -4));
        QCOMPARE(view->property("zoom").toDouble(), 1.0);
        QNativeGestureEvent pinchZoom(Qt::ZoomNativeGesture, pad, 2, under, under, global, 0.25, {});
        QCoreApplication::sendEvent(window, &pinchZoom);
        QCOMPARE(view->property("zoom").toDouble(), 1.25);
        QNativeGestureEvent pinchEnd(Qt::EndNativeGesture, pad, 2, under, under, global, 0, {});
        QCoreApplication::sendEvent(window, &pinchEnd);
        view->setProperty("zoom", 1.0);
        view->setProperty("camX", origin.x());
        view->setProperty("camY", origin.y());

        // Delete takes the selection, and its connection with it.
        QTest::mouseClick(window, Qt::LeftButton, {}, {180, 150});
        QTest::keyClick(window, Qt::Key_Delete);
        QCOMPARE(board->count(), 3);

        // P and a click sticks a post-it, ready to be written on.
        QTest::keyClick(window, Qt::Key_P);
        QCOMPARE(view->property("tool").toString(), QString("postit"));
        QTest::mouseClick(window, Qt::LeftButton, {}, {1000, 500});
        QCOMPARE(board->count(), 4);
        const int postit = board->items().last().id;
        QCOMPARE(board->find(postit)->kind, QString("postit"));
        QTRY_VERIFY(view->property("editing").toBool());
        type("call pat");
        QTest::keyClick(window, Qt::Key_Return);
        QCOMPARE(board->find(postit)->text, QString("call pat"));
        QCOMPARE(board->selectedId(), postit);

        // Turning catches on every eighth of a turn: taken to within a few
        // degrees of 45, it sits at exactly 45, and the angle beside the
        // pointer says so. In between it turns freely.
        auto *angleLabel = window->findChild<QQuickItem *>("angleLabel");
        QTest::mousePress(window, Qt::LeftButton, Qt::AltModifier, {1078, 422});
        QTest::mouseMove(window, QPoint(1095, 445));
        QTest::mouseMove(window, QPoint(1110, 496));
        QCOMPARE(board->find(postit)->rotation, 45.0);
        QVERIFY(view->property("rotateCaught").toBool());
        QVERIFY(angleLabel->isVisible());
        QCOMPARE(angleLabel->property("text").toString(), QString("45°"));
        QTest::mouseMove(window, QPoint(1106, 472));
        QVERIFY(std::abs(board->find(postit)->rotation - 30.2) < 0.5);
        QVERIFY(!view->property("rotateCaught").toBool());
        // And on the angle another shape is turned to.
        board->setRotation(circle.id, 28);
        QTest::mouseMove(window, QPoint(1106, 471));
        QTest::mouseMove(window, QPoint(1106, 472));
        QCOMPARE(board->find(postit)->rotation, 28.0);
        QTest::mouseRelease(window, Qt::LeftButton, Qt::AltModifier, {1106, 472});
        QVERIFY(!angleLabel->isVisible());
        board->setRotation(circle.id, 0);
        board->setRotation(postit, 0);

        // Alt and a handle turn it, by as much as the handle is taken round
        // the middle: the top right corner down to the bottom right is a
        // quarter turn. The size stays as it was.
        const BoardItem upright = *board->find(postit);
        QTest::mousePress(window, Qt::LeftButton, Qt::AltModifier, {1078, 422});
        for (const QPoint &p : {QPoint(1090, 450), QPoint(1105, 500), QPoint(1090, 550), QPoint(1078, 578)})
            QTest::mouseMove(window, p);
        QTest::mouseRelease(window, Qt::LeftButton, Qt::AltModifier, {1078, 578});
        QCOMPARE(board->find(postit)->rotation, 90.0);
        QCOMPARE(board->find(postit)->w, upright.w);
        QCOMPARE(board->find(postit)->x, upright.x);
        // The handle in the middle of a side does the same: a quarter turn back.
        QTest::mousePress(window, Qt::LeftButton, Qt::AltModifier, {1000, 578});
        for (const QPoint &p : {QPoint(1050, 560), QPoint(1075, 520), QPoint(1078, 500)})
            QTest::mouseMove(window, p);
        QTest::mouseRelease(window, Qt::LeftButton, Qt::AltModifier, {1078, 500});
        QCOMPARE(board->find(postit)->rotation, 0.0);
        QTest::keySequence(window, QKeySequence::Undo);
        QCOMPARE(board->find(postit)->rotation, 90.0);
        // A corner still resizes it, along its own turned sides: the handle
        // now at the bottom right is the one that was at the top right.
        const BoardItem turnedNote = *board->find(postit);
        drag({1078, 578}, {1098, 598});
        QCOMPARE(board->find(postit)->rotation, 90.0);
        QVERIFY(std::abs(board->find(postit)->w - (turnedNote.w + 20)) < 0.01);
        QVERIFY(std::abs(board->find(postit)->h - (turnedNote.h + 20)) < 0.01);
        // A side of a turned shape is dragged where it is seen: the one now
        // on top is its left side, and pulling it up widens the shape while
        // the side across from it stays put.
        const BoardItem widened = *board->find(postit);
        const QRectF seen = board->boundsOf(postit);
        const QPoint topSide = (QPointF(seen.center().x(), seen.top()) + origin).toPoint();
        drag(topSide, topSide - QPoint(0, 30));
        QCOMPARE(board->find(postit)->rotation, 90.0);
        QVERIFY(std::abs(board->find(postit)->w - (widened.w + 30)) < 0.01);
        QVERIFY(std::abs(board->find(postit)->h - widened.h) < 0.01);
        QVERIFY(std::abs(board->boundsOf(postit).bottom() - seen.bottom()) < 0.01);
        QVERIFY(std::abs(board->boundsOf(postit).top() - (seen.top() - 30)) < 0.01);
        QTest::keyClick(window, Qt::Key_Comma);
        QCOMPARE(board->find(postit)->rotation, 75.0);

        // The shapes are behind one button too, which shows the one last
        // used; R, O, T and L still pick them.
        auto *shapeMenu = window->findChild<QObject *>("shapeMenu");
        auto *shapesButton = visualChild(window->contentItem(), "tool-shapes");
        QVERIFY(shapesButton);
        QVERIFY(visualChild(window->contentItem(), "tool-postit"));
        QVERIFY(!visualChild(window->contentItem(), "tool-rect"));
        QTest::mouseClick(window, Qt::LeftButton, {}, shapesButton->mapToScene({21, 21}).toPoint());
        QTRY_VERIFY(shapeMenu->property("opened").toBool());
        auto *triangleRow = visualChild(shapeMenu->property("contentItem").value<QQuickItem *>(), "shape-triangle");
        QVERIFY(triangleRow);
        QTest::mouseClick(window, Qt::LeftButton, {}, triangleRow->mapToScene({30, 16}).toPoint());
        QCOMPARE(view->property("tool").toString(), QString("triangle"));
        QTRY_VERIFY(!shapeMenu->property("visible").toBool());
        QCOMPARE(window->property("lastShape").toString(), QString("triangle"));
        QVERIFY(shapesButton->property("active").toBool());
        // The rhombus is in the menu too, and on D.
        QVERIFY(visualChild(shapeMenu->property("contentItem").value<QQuickItem *>(), "shape-rhombus"));
        QTest::keyClick(window, Qt::Key_D);
        QCOMPARE(view->property("tool").toString(), QString("rhombus"));
        QCOMPARE(window->property("lastShape").toString(), QString("rhombus"));
        // And so is the arrow, on W.
        QVERIFY(visualChild(shapeMenu->property("contentItem").value<QQuickItem *>(), "shape-arrow"));
        QTest::keyClick(window, Qt::Key_W);
        QCOMPARE(view->property("tool").toString(), QString("arrow"));
        QCOMPARE(window->property("lastShape").toString(), QString("arrow"));
        QTest::keyClick(window, Qt::Key_O);
        QCOMPARE(window->property("lastShape").toString(), QString("ellipse"));
        QTest::keyClick(window, Qt::Key_Escape);
        QVERIFY(!shapesButton->property("active").toBool());
        QCOMPARE(window->property("lastShape").toString(), QString("ellipse"));
        board->selectOnly(postit);

        // The colors are behind one button, and the number keys still pick them.
        auto *colorMenu = window->findChild<QObject *>("colorMenu");
        auto *colorButton = window->findChild<QQuickItem *>("colorButton");
        QTest::mouseClick(window, Qt::LeftButton, {}, colorButton->mapToScene({21, 21}).toPoint());
        QTRY_VERIFY(colorMenu->property("opened").toBool());
        auto *green = visualChild(colorMenu->property("contentItem").value<QQuickItem *>(), "color-green");
        QVERIFY(green);
        QTest::mouseClick(window, Qt::LeftButton, {}, green->mapToScene({20, 16}).toPoint());
        QCOMPARE(board->find(postit)->color, QString("green"));
        QTRY_VERIFY(!colorMenu->property("visible").toBool());
        QTest::keyClick(window, Qt::Key_2);
        QCOMPARE(board->find(postit)->color, QString("red"));

        // Selecting a shape marks its color in the menu: a blue one, then the
        // red post-it, whatever was picked last.
        const int blue = board->add("rect", 2000, 2000, 50, 50);
        board->setSelectionColor("blue");
        board->selectOnly(blue);
        QTest::mouseClick(window, Qt::LeftButton, {}, colorButton->mapToScene({21, 21}).toPoint());
        QTRY_VERIFY(colorMenu->property("opened").toBool());
        auto *menuContent = colorMenu->property("contentItem").value<QQuickItem *>();
        QVERIFY(visualChild(menuContent, "color-blue")->property("current").toBool());
        QVERIFY(!visualChild(menuContent, "color-red")->property("current").toBool());
        board->selectOnly(postit);
        QVERIFY(visualChild(menuContent, "color-red")->property("current").toBool());
        QVERIFY(!visualChild(menuContent, "color-blue")->property("current").toBool());
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!colorMenu->property("visible").toBool());
        board->removeItem(blue);

        // The outline's style is behind the button beside the colors: the
        // menu sets it and marks it, and S steps on through the styles.
        const int outlined = board->add("rect", 2000, 2000, 50, 50);
        board->selectOnly(outlined);
        auto *strokeMenu = window->findChild<QObject *>("strokeMenu");
        auto *strokeButton = window->findChild<QQuickItem *>("strokeButton");
        QVERIFY(strokeButton->x() > colorButton->x());
        QTest::mouseClick(window, Qt::LeftButton, {}, strokeButton->mapToScene({21, 21}).toPoint());
        QTRY_VERIFY(strokeMenu->property("opened").toBool());
        auto *strokeContent = strokeMenu->property("contentItem").value<QQuickItem *>();
        QVERIFY(visualChild(strokeContent, "stroke-solid")->property("current").toBool());
        auto *dashedRow = visualChild(strokeContent, "stroke-dashed");
        QVERIFY(dashedRow);
        QTest::mouseClick(window, Qt::LeftButton, {}, dashedRow->mapToScene({20, 16}).toPoint());
        QCOMPARE(board->find(outlined)->stroke, QString("dashed"));
        QTRY_VERIFY(!strokeMenu->property("visible").toBool());
        QVERIFY(dashedRow->property("current").toBool());
        QTest::keyClick(window, Qt::Key_S);
        QCOMPARE(board->find(outlined)->stroke, QString("dotted"));
        QTest::keyClick(window, Qt::Key_S);
        QCOMPARE(board->find(outlined)->stroke, QString());
        // A post-it has no outline to style, and keeps its color.
        board->selectOnly(postit);
        QTest::keyClick(window, Qt::Key_S);
        QCOMPARE(board->find(postit)->stroke, QString());
        QTest::keyClick(window, Qt::Key_S);
        QTest::keyClick(window, Qt::Key_S);
        board->removeItem(outlined);

        // The connect button opens the ways to connect. With no connection
        // selected, picking one takes up the connect tool with it; with one
        // selected, it changes that one and leaves the tool alone. A steps on.
        auto *connectMenu = window->findChild<QObject *>("connectMenu");
        auto *connectButton = visualChild(window->contentItem(), "tool-connect");
        QVERIFY(connectButton);
        board->clearSelection();
        QTest::mouseClick(window, Qt::LeftButton, {}, connectButton->mapToScene({21, 21}).toPoint());
        QTRY_VERIFY(connectMenu->property("opened").toBool());
        auto *connectContent = connectMenu->property("contentItem").value<QQuickItem *>();
        QVERIFY(visualChild(connectContent, "connect-end")->property("current").toBool());
        QTest::mouseClick(window, Qt::LeftButton, {},
                          visualChild(connectContent, "connect-none")->mapToScene({20, 16}).toPoint());
        QTRY_VERIFY(!connectMenu->property("visible").toBool());
        QCOMPARE(board->shownArrow(), QString("none"));
        QCOMPARE(view->property("tool").toString(), QString("connect"));
        QTest::keyClick(window, Qt::Key_Escape);
        QCOMPARE(view->property("tool").toString(), QString("select"));
        const int endA = board->add("rect", 3000, 3000, 50, 50), endB = board->add("rect", 3200, 3000, 50, 50);
        const int wire = board->link(endA, endB);
        QCOMPARE(board->find(wire)->arrow, QString("none"));
        board->selectOnly(wire);
        QTest::mouseClick(window, Qt::LeftButton, {}, connectButton->mapToScene({21, 21}).toPoint());
        QTRY_VERIFY(connectMenu->property("opened").toBool());
        QVERIFY(visualChild(connectContent, "connect-none")->property("current").toBool());
        QTest::mouseClick(window, Qt::LeftButton, {},
                          visualChild(connectContent, "connect-start")->mapToScene({20, 16}).toPoint());
        QTRY_VERIFY(!connectMenu->property("visible").toBool());
        QCOMPARE(board->find(wire)->arrow, QString("start"));
        QCOMPARE(view->property("tool").toString(), QString("select"));
        QTest::keyClick(window, Qt::Key_A);
        QCOMPARE(board->find(wire)->arrow, QString("none"));
        QTest::keyClick(window, Qt::Key_A);
        QCOMPARE(board->find(wire)->arrow, QString());
        // Below a line, the menu has how the connection runs; E switches.
        QTest::mouseClick(window, Qt::LeftButton, {}, connectButton->mapToScene({21, 21}).toPoint());
        QTRY_VERIFY(connectMenu->property("opened").toBool());
        auto *straightRow = visualChild(connectContent, "route-straight");
        auto *elbowRow = visualChild(connectContent, "route-elbow");
        QVERIFY(straightRow && elbowRow);
        QVERIFY(straightRow->property("current").toBool());
        QVERIFY(straightRow->mapToScene({0, 0}).y() > visualChild(connectContent, "connect-none")->mapToScene({0, 0}).y());
        QTest::mouseClick(window, Qt::LeftButton, {}, elbowRow->mapToScene({20, 16}).toPoint());
        QTRY_VERIFY(!connectMenu->property("visible").toBool());
        QCOMPARE(board->find(wire)->route, QString("elbow"));
        QCOMPARE(view->property("tool").toString(), QString("select"));
        QTest::keyClick(window, Qt::Key_E);
        QCOMPARE(board->find(wire)->route, QString());
        QTest::keyClick(window, Qt::Key_E);
        QCOMPARE(board->find(wire)->route, QString("elbow"));
        // Enter writes a label on it, halfway along, and Enter finishes.
        QTest::keyClick(window, Qt::Key_Return);
        QVERIFY(view->property("editing").toBool());
        QCOMPARE(view->property("editingKind").toString(), QString("connector"));
        for (char letter : {'y', 'e', 's'})
            QTest::keyClick(window, letter);
        QTest::keyClick(window, Qt::Key_Return);
        QVERIFY(!view->property("editing").toBool());
        QCOMPARE(board->find(wire)->text, QString("yes"));
        // The one label shown among the connections'.
        std::function<QQuickItem *(QQuickItem *)> shownLabel = [&](QQuickItem *item) -> QQuickItem * {
            if (item->objectName() == QLatin1String("connectionLabel") && item->isVisible())
                return item;
            const auto children = item->childItems();
            for (QQuickItem *child : children)
                if (QQuickItem *found = shownLabel(child))
                    return found;
            return nullptr;
        };
        QQuickItem *wireLabel = shownLabel(view);
        QVERIFY(wireLabel);
        const QPointF labelMiddle = wireLabel->mapToItem(view, QPointF(wireLabel->width() / 2, wireLabel->height() / 2));
        const QPointF expected = board->labelPoint(*board->find(wire));
        const double zoomHere = view->property("zoom").toDouble();
        QVERIFY(std::abs(labelMiddle.x() - (expected.x() * zoomHere + view->property("camX").toDouble())) < 1);
        QVERIFY(std::abs(labelMiddle.y() - (expected.y() * zoomHere + view->property("camY").toDouble())) < 1);
        // A double click on the label takes it up again. The connection is
        // far out on the board, so the view goes to it first.
        const QVariant wasX = view->property("camX"), wasY = view->property("camY");
        view->setProperty("camX", view->width() / 2 - expected.x() * zoomHere);
        view->setProperty("camY", view->height() / 2 - expected.y() * zoomHere);
        board->clearSelection();
        QTRY_VERIFY(window->contentItem()->contains(wireLabel->mapToScene({4, 4})));
        QTest::mouseDClick(window, Qt::LeftButton, {}, wireLabel->mapToScene({4, 4}).toPoint());
        QTRY_VERIFY(view->property("editing").toBool());
        QCOMPARE(view->property("editingId").toInt(), wire);
        QTest::keyClick(window, Qt::Key_Escape);
        QVERIFY(!view->property("editing").toBool());
        view->setProperty("camX", wasX);
        view->setProperty("camY", wasY);
        board->selectOnly(endA);
        board->toggle(endB);
        board->removeSelection();
        QCOMPARE(board->shownArrow(), QString());
        board->setSelectionRoute("");
        board->selectOnly(postit);

        // Alt and an arrow lines the selection up on that side.
        QTest::keySequence(window, QKeySequence::SelectAll);
        QCOMPARE(board->selectionCount(), 4);
        QTest::keySequence(window, QKeySequence("Alt+Up"));
        for (const BoardItem &item : board->items())
            QVERIFY(std::abs(board->boundsOf(item.id).top() - board->selectionBounds().top()) < 1e-6);

        QTest::keySequence(window, QKeySequence("Alt+H"));
        for (const BoardItem &item : board->items())
            QVERIFY(std::abs(board->boundsOf(item.id).center().x() - board->selectionBounds().center().x()) < 1e-6);
        QTest::keySequence(window, QKeySequence::Undo);

        // The same from the menu, which also puts shapes in front or behind.
        auto *arrangeMenu = window->findChild<QObject *>("arrangeMenu");
        auto *arrangeButton = window->findChild<QQuickItem *>("arrangeButton");
        auto arrange = [&](const QString &name) {
            QTest::mouseClick(window, Qt::LeftButton, {}, arrangeButton->mapToScene({21, 21}).toPoint());
            QTRY_VERIFY(arrangeMenu->property("opened").toBool());
            auto *row = visualChild(arrangeMenu->property("contentItem").value<QQuickItem *>(), "arrange-" + name);
            QVERIFY(row);
            QTest::mouseClick(window, Qt::LeftButton, {}, row->mapToScene({30, 16}).toPoint());
            QTRY_VERIFY(!arrangeMenu->property("visible").toBool());
        };
        arrange("middle");
        for (const BoardItem &item : board->items())
            QVERIFY(std::abs(board->boundsOf(item.id).center().y() - board->selectionBounds().center().y()) < 1e-6);
        arrange("left");
        for (const BoardItem &item : board->items())
            QVERIFY(std::abs(board->boundsOf(item.id).left() - board->selectionBounds().left()) < 1e-6);
        // Alt+Shift+V spaces them evenly up and down, and the menu does the
        // same across: the gap from each to the next is the same.
        auto evenly = [&](bool across) {
            QVector<QRectF> boxes;
            for (const BoardItem &item : board->items())
                if (!item.isConnector())
                    boxes << board->boundsOf(item.id);
            std::sort(boxes.begin(), boxes.end(), [&](const QRectF &a, const QRectF &b) {
                return across ? a.center().x() < b.center().x() : a.center().y() < b.center().y();
            });
            if (boxes.size() < 3)
                return false;
            const auto gap = [&](int i) {
                return across ? boxes[i + 1].left() - boxes[i].right() : boxes[i + 1].top() - boxes[i].bottom();
            };
            for (int i = 1; i + 1 < boxes.size(); ++i)
                if (std::abs(gap(i) - gap(0)) > 1e-6)
                    return false;
            return true;
        };
        // Set apart first, each further from the last than the one before.
        int apart = 0;
        for (const BoardItem &item : board->items()) {
            if (item.isConnector())
                continue;
            board->selectOnly(item.id);
            board->moveSelection(apart * apart * 400, apart * apart * 300);
            ++apart;
        }
        board->selectAll();
        QVERIFY(!evenly(false));
        QTest::keySequence(window, QKeySequence("Alt+Shift+V"));
        QVERIFY(evenly(false));
        QVERIFY(!evenly(true));
        arrange("spreadAcross");
        QVERIFY(evenly(true));
        QVERIFY(evenly(false));
        board->selectOnly(board->items().first().id);
        const int first = board->items().first().id;
        arrange("front");
        QCOMPARE(board->items().last().id, first);
        QTest::keyClick(window, Qt::Key_BracketLeft);
        QCOMPARE(board->items().first().id, first);

        // Ctrl+G groups the selection, so picking one of them picks them
        // all; the menu, below a line, takes the group apart again, and
        // offers only what there is to do.
        auto *menuItems = arrangeMenu->property("contentItem").value<QQuickItem *>();
        QVERIFY(visualChild(menuItems, "arrange-line")->property("separator").toBool());
        QVERIFY(!visualChild(menuItems, "arrange-group")->property("usable").toBool());
        QVERIFY(!visualChild(menuItems, "arrange-ungroup")->property("usable").toBool());
        board->selectAll();
        const int everything = board->selectionCount();
        QVERIFY(visualChild(menuItems, "arrange-group")->property("usable").toBool());
        QTest::keySequence(window, QKeySequence("Ctrl+G"));
        QVERIFY(board->find(first)->group != 0);
        QVERIFY(!visualChild(menuItems, "arrange-group")->property("usable").toBool());
        // One group is one thing: there is nothing to line it up with.
        QVERIFY(!visualChild(menuItems, "arrange-left")->property("usable").toBool());
        board->selectOnly(first);
        QVERIFY(board->selectionCount() > 1);
        QVERIFY(board->selectionCount() <= everything);
        arrange("ungroup");
        for (const BoardItem &item : board->items())
            QCOMPARE(item.group, 0);
        board->selectOnly(first);
        QCOMPARE(board->selectionCount(), 1);
        // One thing alone can't be grouped, from the menu or the keys.
        QVERIFY(!visualChild(menuItems, "arrange-group")->property("usable").toBool());
        QTest::keySequence(window, QKeySequence("Ctrl+G"));
        QCOMPARE(board->find(first)->group, 0);
        QTest::keySequence(window, QKeySequence("Ctrl+Shift+G"));
        QTest::keySequence(window, QKeySequence::Undo);
        QTest::keySequence(window, QKeySequence::Undo);
        for (const BoardItem &item : board->items())
            QCOMPARE(item.group, 0);
        board->selectOnly(first);

        // I opens the icons; one picked and a click on the canvas places it
        // there, at a size to see, selected and ready to move or size.
        auto *iconMenu = window->findChild<QObject *>("iconMenu");
        QTest::keyClick(window, Qt::Key_I);
        QTRY_VERIFY(iconMenu->property("opened").toBool());
        auto *heartCell = visualChild(iconMenu->property("contentItem").value<QQuickItem *>(), "icon-heart");
        QVERIFY(heartCell);
        QTest::mouseClick(window, Qt::LeftButton, {}, heartCell->mapToScene({19, 19}).toPoint());
        QCOMPARE(view->property("tool").toString(), QString("icon"));
        QTRY_VERIFY(!iconMenu->property("visible").toBool());
        QVERIFY(visualChild(window->contentItem(), "tool-icons")->property("active").toBool());
        const int beforeIcon = board->count();
        QTest::mouseClick(window, Qt::LeftButton, {}, {900, 150});
        QCOMPARE(board->count(), beforeIcon + 1);
        const BoardItem placed = board->items().last();
        QCOMPARE(placed.kind, QString("icon"));
        QCOMPARE(placed.icon, QString("heart"));
        QCOMPARE(placed.w, 64.0);
        QCOMPARE(QPointF(placed.x + 32, placed.y + 32), world({900, 150}));
        QCOMPARE(board->selectedId(), placed.id);
        QCOMPARE(view->property("tool").toString(), QString("select"));
        QCOMPARE(view->property("handleList").toList().size(), 8);
        // There is nothing to write on an icon.
        QTest::mouseDClick(window, Qt::LeftButton, {}, {900, 150});
        QVERIFY(!view->property("editing").toBool());
        board->removeItem(placed.id);

        // A second board, and back.
        QTest::keySequence(window, QKeySequence("Ctrl+N"));
        QCOMPARE(backend.boards().size(), 2);
        QCOMPARE(board->count(), 0);
        QTest::keySequence(window, QKeySequence("Ctrl+Tab"));
        QCOMPARE(board->count(), 4);

        // The boards are behind the name at the top left: it shows the one
        // that is open, and its menu picks another or makes a new one.
        auto *boardMenu = window->findChild<QObject *>("boardMenu");
        auto *boardButton = window->findChild<QQuickItem *>("boardButton");
        auto *boardName = window->findChild<QQuickItem *>("boardName");
        auto *zoomLabel = window->findChild<QQuickItem *>("status");
        QCOMPARE(boardName->property("text").toString(), QString("Board 1"));
        QCOMPARE(zoomLabel->property("text").toString(), QString("100%"));
        QVERIFY(boardButton->mapToScene({0, 0}).x() < 40);
        auto pick = [&](const QString &name) {
            QTest::mouseClick(window, Qt::LeftButton, {}, boardButton->mapToScene({20, 17}).toPoint());
            QTRY_VERIFY(boardMenu->property("opened").toBool());
            QQuickItem *row = nullptr;
            QTRY_VERIFY((row = visualChild(boardMenu->property("contentItem").value<QQuickItem *>(), name)));
            QTest::mouseClick(window, Qt::LeftButton, {}, row->mapToScene({40, 17}).toPoint());
            QTRY_VERIFY(!boardMenu->property("visible").toBool());
        };
        pick("board-1");
        QCOMPARE(backend.currentName(), QString("Board 2"));
        QCOMPARE(boardName->property("text").toString(), QString("Board 2"));
        QCOMPARE(board->count(), 0);
        pick("newBoard");
        QCOMPARE(backend.boards().size(), 3);
        QCOMPARE(boardName->property("text").toString(), QString("Board 3"));
        pick("board-0");
        QCOMPARE(backend.currentName(), QString("Board 1"));
        QCOMPARE(board->count(), 4);

        // The Export menu, beside the board's name, saves it to Downloads as
        // PDF or SVG and says where it went; Templates is next to it.
        auto *noticeLabel = window->findChild<QQuickItem *>("noticeLabel");
        auto *exportButton = visualChild(window->contentItem(), "exportButton");
        auto *templatesButton = visualChild(window->contentItem(), "templatesButton");
        QVERIFY(exportButton && templatesButton);
        QVERIFY(exportButton->mapToScene({0, 0}).x() > boardButton->mapToScene({0, 0}).x() + boardButton->width());
        QCOMPARE(exportButton->mapToScene({0, 0}).y(), boardButton->mapToScene({0, 0}).y());
        QVERIFY(templatesButton->mapToScene({0, 0}).x() > exportButton->mapToScene({0, 0}).x() + exportButton->width());
        QCOMPARE(templatesButton->mapToScene({0, 0}).y(), boardButton->mapToScene({0, 0}).y());
        QVERIFY(!visualChild(window->contentItem(), "export-pdf"));
        auto *exportMenu = window->findChild<QObject *>("exportMenu");
        QVERIFY(exportMenu);
        for (const QString &format : {QString("pdf"), QString("svg")}) {
            QTest::mouseClick(window, Qt::LeftButton, {}, exportButton->mapToScene({20, 17}).toPoint());
            QTRY_VERIFY(exportMenu->property("opened").toBool());
            auto *row = visualChild(exportMenu->property("contentItem").value<QQuickItem *>(), "export-" + format);
            QVERIFY(row);
            QTest::mouseClick(window, Qt::LeftButton, {}, row->mapToScene({30, 16}).toPoint());
            QTRY_VERIFY(!exportMenu->property("visible").toBool());
            const QString saved = dir.path() + "/downloads/Board 1." + format;
            QVERIFY(QFile::exists(saved));
            QTRY_VERIFY(noticeLabel->isVisible());
            QCOMPARE(noticeLabel->property("text").toString(), "Saved to " + saved);
        }
        // Ctrl+E opens it too, and Escape closes it.
        QTest::keyClick(window, Qt::Key_E, Qt::ControlModifier);
        QTRY_VERIFY(exportMenu->property("opened").toBool());
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!exportMenu->property("visible").toBool());

        // A template from the menu lands in the middle of the view, all of
        // it selected, so a drag moves it as one.
        auto *templatesMenu = window->findChild<QObject *>("templatesMenu");
        QVERIFY(templatesMenu);
        for (const QString &name : {QString("kanban"), QString("flowchart"), QString("mindmap"),
                                    QString("matrix"), QString("swot")}) {
            QTest::mouseClick(window, Qt::LeftButton, {}, templatesButton->mapToScene({20, 17}).toPoint());
            QTRY_VERIFY(templatesMenu->property("opened").toBool());
            QVERIFY(visualChild(templatesMenu->property("contentItem").value<QQuickItem *>(), "template-" + name));
            QTest::keyClick(window, Qt::Key_Escape);
            QTRY_VERIFY(!templatesMenu->property("visible").toBool());
        }
        const int beforeTemplate = board->count();
        QTest::keyClick(window, Qt::Key_T, Qt::ControlModifier);
        QTRY_VERIFY(templatesMenu->property("opened").toBool());
        auto *swotRow = visualChild(templatesMenu->property("contentItem").value<QQuickItem *>(), "template-swot");
        QTest::mouseClick(window, Qt::LeftButton, {}, swotRow->mapToScene({30, 16}).toPoint());
        QTRY_VERIFY(!templatesMenu->property("visible").toBool());
        QCOMPARE(board->count(), beforeTemplate + 4);
        QCOMPARE(board->selectionCount(), 4);
        {
            const QRectF placed = board->selectionBounds();
            const double z = view->property("zoom").toDouble();
            const QPointF shown((view->width() / 2 - view->property("camX").toDouble()) / z,
                                (view->height() / 2 - view->property("camY").toDouble()) / z);
            QVERIFY(std::abs(placed.center().x() - shown.x()) < 1);
            QVERIFY(std::abs(placed.center().y() - shown.y()) < 1);
            // All of it is in view.
            QVERIFY(placed.width() * z <= view->width() && placed.height() * z <= view->height());
            const QPoint grab = view->mapToScene({placed.left() * z + view->property("camX").toDouble() + 30,
                                                  placed.top() * z + view->property("camY").toDouble() + 30}).toPoint();
            QTest::mousePress(window, Qt::LeftButton, {}, grab);
            for (int step = 1; step <= 5; ++step)
                QTest::mouseMove(window, grab + QPoint(step * 10, 0));
            QTest::mouseRelease(window, Qt::LeftButton, {}, grab + QPoint(50, 0));
            QCOMPARE(board->selectionCount(), 4);
            QVERIFY(std::abs(board->selectionBounds().left() - (placed.left() + 50 / z)) < 1);
            board->undo();
            board->undo();
            QCOMPARE(board->count(), beforeTemplate);
        }

        // The pencil on a row renames that board, without opening it and
        // without closing the menu under the name being typed.
        auto rowAction = [&](const QString &row, const QString &action) {
            QTest::mouseClick(window, Qt::LeftButton, {}, boardButton->mapToScene({20, 17}).toPoint());
            QTRY_VERIFY(boardMenu->property("opened").toBool());
            auto *content = boardMenu->property("contentItem").value<QQuickItem *>();
            QQuickItem *item = nullptr;
            QTRY_VERIFY((item = visualChild(content, row)));
            // The pencil and the cross show on the row the pointer is over.
            QTest::mouseMove(window, item->mapToScene({40, 17}).toPoint());
            QQuickItem *button = visualChild(content, action);
            QVERIFY(button);
            QTRY_VERIFY(button->isVisible());
            QTest::mouseClick(window, Qt::LeftButton, {}, button->mapToScene({13, 13}).toPoint());
        };
        rowAction("board-1", "rename-1");
        QVERIFY(boardMenu->property("opened").toBool());
        QCOMPARE(backend.currentName(), QString("Board 1"));
        QTRY_VERIFY(window->activeFocusItem() && window->activeFocusItem()->inherits("QQuickTextInput"));
        QTest::keySequence(window, QKeySequence::SelectAll);
        type("ideas");
        QTest::keyClick(window, Qt::Key_Return);
        QCOMPARE(backend.boards().at(1).toMap().value("name").toString(), QString("ideas"));
        QCOMPARE(backend.currentName(), QString("Board 1"));
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!boardMenu->property("visible").toBool());

        // The cross asks before deleting, and doesn't open the board either.
        auto *confirm = window->findChild<QObject *>("confirm");
        rowAction("board-2", "delete-2");
        QTRY_VERIFY(confirm->property("opened").toBool());
        QCOMPARE(backend.currentName(), QString("Board 1"));
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!confirm->property("visible").toBool());
        QCOMPARE(backend.boards().size(), 3);

        // B opens and closes it, and F2 opens it to rename the board.
        QTest::keyClick(window, Qt::Key_B);
        QTRY_VERIFY(boardMenu->property("opened").toBool());
        QTest::keyClick(window, Qt::Key_B);
        QTRY_VERIFY(!boardMenu->property("visible").toBool());
        QTest::keyClick(window, Qt::Key_F2);
        QTRY_VERIFY(boardMenu->property("opened").toBool());
        QTRY_VERIFY(qobject_cast<QQuickItem *>(window->activeFocusItem())
                    && window->activeFocusItem()->inherits("QQuickTextInput"));
        QTest::keySequence(window, QKeySequence::SelectAll);
        type("plans");
        QTest::keyClick(window, Qt::Key_Return);
        QCOMPARE(backend.currentName(), QString("plans"));
        QTRY_COMPARE(boardName->property("text").toString(), QString("plans"));
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!boardMenu->property("visible").toBool());

        auto *help = window->findChild<QObject *>("help");
        QTest::keyClick(window, '?');
        QTRY_VERIFY(help->property("opened").toBool());
        // A Material popup animates out: `opened` drops at once, `visible` after.
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!help->property("visible").toBool());

        // Ctrl+L locks the selection where it is: a drag on it draws a band
        // instead of moving it, a click selects it with a lock beside it,
        // Delete only says how to unlock it, and Ctrl+L again unlocks it.
        {
            const double z = view->property("zoom").toDouble();
            const double camX = view->property("camX").toDouble(), camY = view->property("camY").toDouble();
            auto onScreen = [&](double x, double y) {
                return view->mapToScene({x * z + camX, y * z + camY}).toPoint();
            };
            const QPointF middle((view->width() / 2 - camX) / z, (view->height() / 2 - camY) / z);
            const int fixed = board->add("rect", middle.x() - 100, middle.y() - 60, 200, 120);
            QTest::keyClick(window, Qt::Key_Escape);
            board->selectOnly(fixed);
            QTest::keyClick(window, Qt::Key_L, Qt::ControlModifier);
            QVERIFY(board->find(fixed)->locked);
            QCOMPARE(noticeLabel->property("text").toString(), QString("Locked. Ctrl+L unlocks it."));
            board->clearSelection();
            const QPoint from = onScreen(middle.x() - 50, middle.y());
            QTest::mousePress(window, Qt::LeftButton, {}, from);
            for (int step = 1; step <= 5; ++step)
                QTest::mouseMove(window, from + QPoint(step * 20, step * 10));
            QCOMPARE(view->property("mode").toString(), QString("band"));
            QTest::mouseRelease(window, Qt::LeftButton, {}, from + QPoint(100, 50));
            QCOMPARE(board->find(fixed)->x, middle.x() - 100);
            QVERIFY(!board->isSelected(fixed));
            QTest::mouseClick(window, Qt::LeftButton, {}, from);
            QCOMPARE(board->selectedId(), fixed);
            std::function<QQuickItem *(QQuickItem *)> shownBadge = [&](QQuickItem *item) -> QQuickItem * {
                if (item->objectName() == QLatin1String("lockBadge") && item->isVisible())
                    return item;
                const auto children = item->childItems();
                for (QQuickItem *child : children)
                    if (QQuickItem *found = shownBadge(child))
                        return found;
                return nullptr;
            };
            QQuickItem *badge = shownBadge(view);
            QVERIFY(badge);
            QVERIFY(view->property("handleList").toList().isEmpty());
            // It sits on the top corner of the shape's outline, both drawn
            // over the board: a shape over that corner, drawn later,
            // doesn't hide them.
            const QPointF corner = view->mapFromScene(onScreen(middle.x() + 100, middle.y() - 60));
            const QPointF badgeMiddle = badge->mapToItem(view, QPointF(badge->width() / 2, badge->height() / 2));
            QVERIFY(std::abs(badgeMiddle.x() - corner.x()) < 4);
            QVERIFY(std::abs(badgeMiddle.y() - corner.y()) < 4);
            const int neighbour = board->add("rect", middle.x() + 60, middle.y() - 100, 120, 70);
            board->selectOnly(fixed);
            QCOMPARE(board->itemAt(middle.x() + 100, middle.y() - 60, 0), neighbour);
            QVERIFY(badge->parentItem()->objectName() == QLatin1String("lockedOutline"));
            badge = badge->parentItem();
            // The badge is painted after the layer the shapes are in.
            std::function<QQuickItem *(QQuickItem *)> drawnShape = [&](QQuickItem *item) -> QQuickItem * {
                if (item->property("itemId").toInt() == neighbour)
                    return item;
                const auto children = item->childItems();
                for (QQuickItem *child : children)
                    if (QQuickItem *found = drawnShape(child))
                        return found;
                return nullptr;
            };
            QQuickItem *layer = drawnShape(view);
            QVERIFY(layer);
            while (layer->parentItem() != badge->parentItem())
                layer = layer->parentItem();
            const auto siblings = badge->parentItem()->childItems();
            QVERIFY(badge->z() > layer->z()
                    || (badge->z() == layer->z() && siblings.indexOf(badge) > siblings.indexOf(layer)));
            board->removeItem(neighbour);
            board->selectOnly(fixed);
            QTest::keyClick(window, Qt::Key_Delete);
            QVERIFY(board->find(fixed));
            QTest::keyClick(window, Qt::Key_Right);
            QCOMPARE(board->find(fixed)->x, middle.x() - 100);
            QTest::keyClick(window, Qt::Key_Return);
            QVERIFY(!view->property("editing").toBool());
            QTest::keyClick(window, Qt::Key_L, Qt::ControlModifier);
            QVERIFY(!board->find(fixed)->locked);
            QCOMPARE(noticeLabel->property("text").toString(), QString("Unlocked"));
            QVERIFY(!shownBadge(view));
            QTest::keyClick(window, Qt::Key_Delete);
            QVERIFY(!board->find(fixed));
        }

        // M and the picture in the toolbar ask for image files. What is
        // picked lands in the middle of the view, selected, as large as it
        // is; several are fanned out.
        FakePicker picker;
        backend.setFilePicker(&picker);
        QTest::keyClick(window, Qt::Key_M);
        QCOMPARE(picker.asked, 1);
        auto *imageButton = visualChild(window->contentItem(), "tool-image");
        QVERIFY(imageButton);
        QTest::mouseClick(window, Qt::LeftButton, {}, imageButton->mapToScene({21, 21}).toPoint());
        QCOMPARE(picker.asked, 2);
        const QString small = pictureAt(dir.path() + "/small.png", 120, 80);
        const QString other = pictureAt(dir.path() + "/other.png", 60, 60, Qt::blue);
        int shapesBefore = board->count();
        emit picker.imagesSelected({QUrl::fromLocalFile(small), QUrl::fromLocalFile(other)});
        QCOMPARE(board->count(), shapesBefore + 2);
        QCOMPARE(board->selectionCount(), 2);
        QCOMPARE(view->property("tool").toString(), QString("select"));
        const BoardItem *lower = nullptr, *upper = nullptr;
        // The two newest images, the later one over the earlier.
        for (int id = 1; id < 10000; ++id) {
            const BoardItem *item = board->find(id);
            if (item && item->kind == QLatin1String("image")) {
                lower = upper;
                upper = item;
            }
        }
        QVERIFY(lower && upper);
        const double zoomNow = view->property("zoom").toDouble();
        const QPointF shown((view->width() / 2 - view->property("camX").toDouble()) / zoomNow,
                            (view->height() / 2 - view->property("camY").toDouble()) / zoomNow);
        QVERIFY(std::abs(lower->x + lower->w / 2 - shown.x()) < 0.01);
        QVERIFY(std::abs(lower->y + lower->h / 2 - shown.y()) < 0.01);
        QVERIFY(lower->w <= 120 && std::abs(lower->w / lower->h - 1.5) < 0.001);
        QVERIFY(std::abs(upper->x + upper->w / 2 - shown.x() - 24) < 0.01);
        // The picture is shown once it has been read.
        QQuickItem *shownPicture = nullptr;
        QTRY_VERIFY((shownPicture = pictureOf(view, lower->image)));
        QTRY_COMPARE(shownPicture->property("status").toInt(), 1);
        // It is written on no more than an icon is.
        QTest::keyClick(window, Qt::Key_Escape);
        board->selectOnly(lower->id);
        QTest::keyClick(window, Qt::Key_Return);
        QVERIFY(!view->property("editing").toBool());

        // Space, pressed and let go, shows the selected image large over
        // the board: as large as it is, not as it was sized on the canvas.
        auto *preview = window->findChild<QObject *>("preview");
        QVERIFY(preview);
        board->setGeometry(lower->id, lower->x, lower->y, 30, 20);
        QTest::keyClick(window, Qt::Key_Space);
        QTRY_VERIFY(preview->property("opened").toBool());
        auto *enlarged = visualChild(preview->property("contentItem").value<QQuickItem *>(), "previewImage");
        QVERIFY(enlarged);
        QVERIFY(enlarged->property("source").toString().endsWith(lower->image));
        QTRY_COMPARE(enlarged->property("status").toInt(), 1);
        QCOMPARE(enlarged->width(), 120.0);
        QCOMPARE(enlarged->height(), 80.0);
        // The board's keys wait while it is shown.
        shapesBefore = board->count();
        QTest::keyClick(window, Qt::Key_Delete);
        QCOMPARE(board->count(), shapesBefore);
        // Space puts it away again, and so does Escape or a click.
        QTest::keyClick(window, Qt::Key_Space);
        QTRY_VERIFY(!preview->property("visible").toBool());
        QTest::keyClick(window, Qt::Key_Space);
        QTRY_VERIFY(preview->property("opened").toBool());
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!preview->property("visible").toBool());
        QTest::keyClick(window, Qt::Key_Space);
        QTRY_VERIFY(preview->property("opened").toBool());
        QTest::mouseClick(window, Qt::LeftButton, {}, {20, 20});
        QTRY_VERIFY(!preview->property("visible").toBool());
        QCOMPARE(board->selectedId(), lower->id);
        // A drag with Space held still pans, and shows nothing.
        {
            const double camBefore = view->property("camX").toDouble();
            const QPoint from = view->mapToScene({400, 500}).toPoint();
            QTest::keyPress(window, Qt::Key_Space);
            QTest::mousePress(window, Qt::LeftButton, {}, from);
            QTest::mouseMove(window, from + QPoint(40, 0));
            QTest::mouseRelease(window, Qt::LeftButton, {}, from + QPoint(40, 0));
            QTest::keyRelease(window, Qt::Key_Space);
            QCOMPARE(view->property("camX").toDouble(), camBefore + 40);
            QVERIFY(!preview->property("opened").toBool());
        }
        // Only an image selected alone is shown.
        board->selectOnly(lower->id);
        board->toggle(upper->id);
        QTest::keyClick(window, Qt::Key_Space);
        board->clearSelection();
        QTest::keyClick(window, Qt::Key_Space);
        QVERIFY(!preview->property("opened").toBool());
        // One whose file is gone says so.
        const int lost = board->addImage(QString(40, 'b') + ".png", 900, 900, 80, 60);
        QVERIFY(lost);
        board->selectOnly(lost);
        QTest::keyClick(window, Qt::Key_Space);
        QTRY_VERIFY(preview->property("opened").toBool());
        auto *previewError = visualChild(preview->property("contentItem").value<QQuickItem *>(), "previewError");
        QVERIFY(previewError);
        QTRY_VERIFY(previewError->isVisible());
        QCOMPARE(previewError->property("text").toString(), QString("Could not read this image"));
        QTest::keyClick(window, Qt::Key_Space);
        QTRY_VERIFY(!preview->property("visible").toBool());
        board->removeSelection();
        // The engine says so too, once for the canvas and once for the
        // preview; that is the one warning this is allowed.
        warnings.removeIf([](const QString &warning) { return warning.contains(QString(40, 'b') + ".png"); });

        // What is no image is said to be none, and adds nothing.
        QFile notes(dir.path() + "/notes.png");
        QVERIFY(notes.open(QIODevice::WriteOnly));
        notes.write("words");
        notes.close();
        shapesBefore = board->count();
        emit picker.imagesSelected({QUrl::fromLocalFile(notes.fileName())});
        QCOMPARE(board->count(), shapesBefore);
        QTRY_VERIFY(noticeLabel->isVisible());
        QCOMPARE(noticeLabel->property("text").toString(), QString("Could not read notes.png as an image"));
        emit picker.failed();
        QCOMPARE(noticeLabel->property("text").toString(), QString("Could not open the file dialog"));

        // A file dragged in from the file manager lands where it is dropped.
        {
            QMimeData dragged;
            dragged.setUrls({QUrl::fromLocalFile(small)});
            const QPointF at = view->mapToScene({300, 200});
            QDragEnterEvent enter(at, Qt::CopyAction, &dragged, Qt::LeftButton, Qt::NoModifier);
            QCoreApplication::sendEvent(window, &enter);
            QDragMoveEvent move(at, Qt::CopyAction, &dragged, Qt::LeftButton, Qt::NoModifier);
            QCoreApplication::sendEvent(window, &move);
            QDropEvent drop(at, Qt::CopyAction, &dragged, Qt::LeftButton, Qt::NoModifier);
            QCoreApplication::sendEvent(window, &drop);
            QCOMPARE(board->count(), shapesBefore + 1);
            const BoardItem *dropped = board->find(board->selectedId());
            QVERIFY(dropped && dropped->kind == QLatin1String("image"));
            const double z = view->property("zoom").toDouble();
            QVERIFY(std::abs(dropped->x + dropped->w / 2 - (300 - view->property("camX").toDouble()) / z) < 1);
            QVERIFY(std::abs(dropped->y + dropped->h / 2 - (200 - view->property("camY").toDouble()) / z) < 1);
        }

        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join('\n')));
        QCoreApplication::removeTranslator(&translator);
    }

    void windowDrawsFrames() {
        QTemporaryDir dir;
        Translator translator(dir.path() + "/language");
        QCoreApplication::installTranslator(&translator);
        Theme theme(dir.path());
        Backend backend(dir.path() + "/boards");
        Board *board = backend.board();
        DotGrid::registerType();
        PinchPan::registerType();

        QQmlApplicationEngine engine;
        QStringList warnings;
        connect(&engine, &QQmlEngine::warnings, this, [&](const QList<QQmlError> &errors) {
            for (const auto &error : errors)
                warnings << error.toString();
        });
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.rootContext()->setContextProperty("board", board);
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
        QVERIFY(window);
        QVERIFY(QTest::qWaitForWindowExposed(window));
        window->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(window));
        auto *view = window->findChild<QQuickItem *>("view");
        auto drag = [&](QPoint from, QPoint to) {
            QTest::mousePress(window, Qt::LeftButton, {}, from);
            for (int i = 1; i <= 5; ++i)
                QTest::mouseMove(window, from + (to - from) * i / 5);
            QTest::mouseRelease(window, Qt::LeftButton, {}, to);
        };
        const QPointF origin(view->property("camX").toDouble(), view->property("camY").toDouble());
        auto world = [&](QPoint p) { return QPointF(p) - origin; };

        // A rectangle, then F and a drag around it draws a frame that holds it.
        QTest::keyClick(window, Qt::Key_R);
        drag({200, 200}, {300, 260});
        const int rect = board->items().last().id;
        QTest::keyClick(window, Qt::Key_F);
        QCOMPARE(view->property("tool").toString(), QString("frame"));
        drag({150, 150}, {450, 350});
        QCOMPARE(view->property("tool").toString(), QString("select"));
        const BoardItem frame = board->items().first();
        QCOMPARE(frame.kind, QString("frame"));
        QCOMPARE(QRectF(frame.x, frame.y, frame.w, frame.h), QRectF(world({150, 150}), QSizeF(300, 200)));
        QCOMPARE(board->contents(frame.id), QSet<int>({rect}));
        auto *frameItem = visualChild(window->contentItem(), "frame-" + QString::number(frame.id));
        QVERIFY(frameItem);
        auto *frameName = visualChild(frameItem, "frameName");
        QVERIFY(frameName);
        QCOMPARE(frameName->property("text").toString(), QString("Frame 1"));

        // A drag inside it, where it is empty, picks out what is in it.
        board->clearSelection();
        drag({160, 160}, {320, 280});
        QCOMPARE(board->selectedId(), rect);
        // A click there selects the frame.
        QTest::mouseClick(window, Qt::LeftButton, {}, {400, 300});
        QCOMPARE(board->selectedId(), frame.id);

        // Dragged by its name, it takes the rectangle with it; one undo puts
        // both back.
        board->clearSelection();
        drag({160, 140}, {260, 140});
        QCOMPARE(board->selectedId(), frame.id);
        QCOMPARE(board->find(frame.id)->x, frame.x + 100);
        QCOMPARE(board->find(rect)->x, world({200, 200}).x() + 100);
        QTest::keySequence(window, QKeySequence::Undo);
        QCOMPARE(board->find(rect)->x, world({200, 200}).x());

        // Double-clicking the name renames the frame.
        QTest::mouseDClick(window, Qt::LeftButton, {}, {170, 140});
        QTRY_VERIFY(view->property("editing").toBool());
        QTest::keySequence(window, QKeySequence::SelectAll);
        for (const char *c = "Ideas"; *c; ++c)
            QTest::keyClick(window, *c);
        QTest::keyClick(window, Qt::Key_Return);
        QCOMPARE(board->find(frame.id)->text, QString("Ideas"));
        QVERIFY(!view->property("editing").toBool());
        // A double click inside writes, as on the canvas.
        QTest::mouseDClick(window, Qt::LeftButton, {}, {400, 320});
        QTRY_VERIFY(view->property("editing").toBool());
        QCOMPARE(view->property("editingKind").toString(), QString("text"));
        QTest::keyClick(window, Qt::Key_Escape);

        // Shift+F still fits everything in the window.
        view->setProperty("zoom", 3.0);
        QTest::keyClick(window, Qt::Key_F, Qt::ShiftModifier);
        QVERIFY(view->property("zoom").toDouble() < 3.0);
        QCOMPARE(view->property("tool").toString(), QString("select"));

        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join('\n')));
        QCoreApplication::removeTranslator(&translator);
    }

};

QTEST_MAIN(SlateTests)
#include "slate_tests.moc"
