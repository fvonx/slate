import QtQuick
import QtQuick.Shapes
import Qt.labs.qmlmodels
import Slate

// The infinite canvas: a camera over the board's items, and every gesture
// made on it. Items live in world coordinates under one scaled item, so
// panning and zooming move a single transform; handles and guides are drawn
// over it in screen coordinates, so they stay the same size at any zoom.
Item {
    id: view
    clip: true
    focus: true

    property string tool: "select"
    // The icon the icon tool places.
    property string iconName: "star"
    property real camX: 0
    property real camY: 0
    property real zoom: 1
    readonly property real minZoom: 0.05
    readonly property real maxZoom: 8

    property bool spaceHeld: false
    // Space pressed and let go without a drag in between is a tap, which
    // the window takes as a wish to look at the selected image; with a
    // drag it pans, and is no tap.
    property bool spaceTap: false
    signal spaceTapped()
    property point pointer: Qt.point(width / 2, height / 2)
    property bool pointerInside: false

    // What the press in progress is doing: pan, move, band, draw, text,
    // resize, rotate, endpoint, or connect.
    property string mode: ""
    property point pressAt
    property point lastAt
    property point pressWorld
    property bool moved: false
    property int drawId: 0
    property var activeHandle: null
    property rect startBox
    property int startFont: 24
    property real startRotation: 0
    property real startAngle: 0
    property bool altHeld: false
    property bool rotateCaught: false
    // The angle shown beside the pointer while something is turned or a
    // line is drawn, and whether it has caught on a step.
    property real shownAngle: 0
    property point grabOffset
    property point startA
    property point startB
    property bool bandAdd: false
    property rect bandRect
    // The frame a band was started inside of, which a click selects.
    property int bandFrame: 0
    // How tall a frame's name is on screen, above its top.
    readonly property real frameLabelHeight: 24
    // Where the selection was when its drag began, and the lines it is
    // lined up on now.
    property rect moveStart
    property var guides: []

    property int hoverId: 0
    property string hoverEdge: ""
    property real hoverEdgeRotation: 0
    property var hoverHandle: null
    property rect hoverBox
    property real hoverRotation: 0
    property int sourceId: 0
    property int targetId: 0
    property rect targetBox
    property real targetRotation: 0

    property int editingId: 0
    property string editingKind: ""
    property rect editBox
    property real editRotation: 0
    readonly property bool editing: editingId !== 0

    property bool restoring: false
    property bool pendingCenter: false

    function toWorld(p) { return Qt.point((p.x - camX) / zoom, (p.y - camY) / zoom) }
    function toScreen(p) { return Qt.point(p.x * zoom + camX, p.y * zoom + camY) }
    function sx(x) { return x * zoom + camX }
    function sy(y) { return y * zoom + camY }

    // Where something new lands: under the pointer when it is over the
    // canvas, in the middle of what is visible otherwise.
    function insertPoint() { return toWorld(pointerInside ? pointer : Qt.point(width / 2, height / 2)) }
    function focusPoint() { return pointerInside ? pointer : Qt.point(width / 2, height / 2) }

    // How a dashed or a dotted outline is broken up, in widths of the line. A
    // dot is a dash too short to see, with round ends.
    function dashesOf(style) { return style === "dashed" ? [4, 3] : [0.1, 2.5] }

    function inkOf(key) { return key ? theme.colors[key] : theme.foreground }

    // A post-it is yellow until it is given another color, and its words are
    // black or white, whichever reads on the paper.
    function paperOf(key) { return theme.colors[key || "yellow"] }
    function readable(c) { return 0.299 * c.r + 0.587 * c.g + 0.114 * c.b > 0.55 ? "black" : "white" }

    // A point turned about another, by degrees.
    function spin(px, py, cx, cy, degrees) {
        const r = degrees * Math.PI / 180, c = Math.cos(r), s = Math.sin(r)
        return Qt.point(cx + (px - cx) * c - (py - cy) * s, cy + (px - cx) * s + (py - cy) * c)
    }

    // --- Camera ------------------------------------------------------------

    function clampZoom(z) { return Math.max(minZoom, Math.min(maxZoom, z)) }

    function setZoomAround(pt, z) {
        const w = toWorld(pt)
        batching = true
        zoom = z
        camX = pt.x - w.x * z
        camY = pt.y - w.y * z
        batching = false
        saveView()
    }

    // A wheel notch or a key glides to its zoom; a pinch or a touchpad
    // scroll already arrives in small steps and is applied as it comes.
    property point zoomAnchor
    property real zoomDrive: 1
    onZoomDriveChanged: if (zoomAnim.running) setZoomAround(zoomAnchor, zoomDrive)
    NumberAnimation {
        id: zoomAnim
        target: view
        property: "zoomDrive"
        duration: 140
        easing.type: Easing.OutCubic
    }

    function zoomAt(pt, factor, animate) {
        stopGlide()
        if (!animate) {
            zoomAnim.stop()
            setZoomAround(pt, clampZoom(zoom * factor))
            return
        }
        const target = clampZoom((zoomAnim.running ? zoomAnim.to : zoom) * factor)
        zoomAnim.stop()
        zoomAnchor = pt
        zoomAnim.from = zoom
        zoomAnim.to = target
        zoomAnim.start()
    }

    // --- Two fingers on a touchpad -----------------------------------------
    //
    // The board is held by the fingers: every scroll event moves the camera
    // at once and by exactly what it says, fractions of a pixel included, as
    // a drag with Space held does. Lifting the fingers while they move lets
    // the board glide on and come to rest.

    // The movement a touchpad event carries. Qt rounds the pixel delta to
    // whole pixels, which turns a slow stroke into steps; on Wayland the
    // angle delta holds the same movement twelve times finer. It is used
    // when the two agree, so a device that fills them differently falls
    // back to whole pixels.
    function fingerDelta(wheel) {
        const px = wheel.pixelDelta, fine = Qt.point(wheel.angleDelta.x / 12, wheel.angleDelta.y / 12)
        const agree = Math.abs(fine.x - px.x) <= 1 && Math.abs(fine.y - px.y) <= 1
        // Hyprland slows touchpad scrolling down for reading; a board moves
        // as far as the fingers do.
        const gain = 1 / theme.scrollFactor
        return agree ? Qt.point(fine.x * gain, fine.y * gain) : Qt.point(px.x * gain, px.y * gain)
    }

    // The last moments of the stroke, from which the glide takes its speed.
    property var strokeTrail: []
    property real glideVX: 0
    property real glideVY: 0
    readonly property bool gliding: glide.running

    function fingerPan(wheel) {
        const now = Date.now()
        if (wheel.phase === Qt.ScrollBegin)
            strokeTrail = []
        stopGlide()
        zoomAnim.stop()
        const d = fingerDelta(wheel)
        if (d.x !== 0 || d.y !== 0) {
            moveCamera(camX + d.x, camY + d.y)
            strokeTrail.push({ t: now, x: d.x, y: d.y })
            while (strokeTrail.length > 1 && now - strokeTrail[0].t > 90)
                strokeTrail.shift()
        }
        if (wheel.phase === Qt.ScrollEnd)
            startGlide(now)
    }

    // Only a stroke that was still moving when the fingers left glides: one
    // that slowed to a stop, or whose touchpad already sent its own
    // momentum, ends with nothing recent in its trail.
    function startGlide(now) {
        const recent = strokeTrail.filter(e => now - e.t <= 90)
        strokeTrail = []
        if (recent.length < 2) {
            settle()
            return
        }
        // The first event's movement happened before the span measured.
        const span = Math.max(recent[recent.length - 1].t - recent[0].t, 8) / 1000
        let dx = 0, dy = 0
        for (let i = 1; i < recent.length; ++i) {
            dx += recent[i].x
            dy += recent[i].y
        }
        const limit = 6000
        glideVX = Math.max(-limit, Math.min(limit, dx / span))
        glideVY = Math.max(-limit, Math.min(limit, dy / span))
        if (Math.hypot(glideVX, glideVY) < 200) {
            settle()
            return
        }
        glide.start()
    }

    function stopGlide() {
        if (glide.running)
            glide.stop()
    }

    FrameAnimation {
        id: glide
        onTriggered: {
            // A frame that took long must not throw the board.
            const dt = Math.min(frameTime, 0.05)
            const keep = Math.exp(-dt / 0.3)
            view.moveCamera(view.camX + view.glideVX * dt, view.camY + view.glideVY * dt)
            view.glideVX *= keep
            view.glideVY *= keep
            if (Math.hypot(view.glideVX, view.glideVY) < 20) {
                stop()
                view.settle()
            }
        }
    }

    // At rest the board sits on whole device pixels, so lines and text are
    // crisp; while it moves it may sit between them, so it moves evenly.
    function settle() {
        const dpr = Screen.devicePixelRatio
        moveCamera(Math.round(camX * dpr) / dpr, Math.round(camY * dpr) / dpr)
    }

    // Moves the camera in one step, so the view is saved once rather than
    // once for each coordinate.
    property bool batching: false
    function moveCamera(x, y) {
        batching = true
        camX = x
        camY = y
        batching = false
        saveView()
    }

    function resetZoom() { zoomAt(Qt.point(width / 2, height / 2), 1 / zoom, true) }

    // Zooms out just enough for a part of the board to be seen whole, about
    // its middle, when it doesn't fit as it is.
    function reveal(b) {
        const room = Math.min((width - 160) / Math.max(b.width, 1), (height - 220) / Math.max(b.height, 1))
        if (room >= zoom)
            return
        zoomAnim.stop()
        stopGlide()
        const z = clampZoom(room)
        const cx = b.x + b.width / 2, cy = b.y + b.height / 2
        zoom = z
        camX = width / 2 - cx * z
        camY = height / 2 - cy * z
    }

    function fit() {
        zoomAnim.stop()
        stopGlide()
        const b = board.contentBounds()
        if (board.count === 0) {
            zoom = 1
            camX = width / 2
            camY = height / 2
            return
        }
        const z = clampZoom(Math.min((width - 160) / Math.max(b.width, 1), (height - 220) / Math.max(b.height, 1), 2))
        zoom = z
        camX = width / 2 - (b.x + b.width / 2) * z
        camY = height / 2 - (b.y + b.height / 2) * z
    }

    // Each board remembers where it was looked at. A new one starts with its
    // origin in the middle, once the window has a size to find the middle of.
    function restoreView() {
        zoomAnim.stop()
        stopGlide()
        restoring = true
        const saved = board.hasView, x = board.viewX, y = board.viewY, z = board.viewZoom
        mode = ""
        hoverId = 0
        editingId = 0
        zoom = saved ? clampZoom(z) : 1
        camX = saved ? x : 0
        camY = saved ? y : 0
        pendingCenter = !saved
        restoring = false
        center()
    }

    function center() {
        if (!pendingCenter || width <= 0 || height <= 0)
            return
        pendingCenter = false
        camX = width / 2
        camY = height / 2
    }

    function saveView() {
        if (!restoring && !batching && !pendingCenter)
            board.setView(camX, camY, zoom)
    }

    onCamXChanged: saveView()
    onCamYChanged: saveView()
    onZoomChanged: saveView()
    onWidthChanged: center()
    onHeightChanged: center()
    Component.onCompleted: restoreView()

    Connections {
        target: board
        function onLoaded() { view.restoreView() }
    }

    // --- Editing text --------------------------------------------------------

    function beginEdit(id) {
        if (editing)
            commitEdit()
        const it = board.item(id)
        if (!it.kind || it.kind === "line" || it.kind === "icon" || it.kind === "image" || it.locked)
            return
        board.checkpoint()
        board.selectOnly(id)
        editingKind = it.kind
        // A connection's label is written where it shows, halfway along,
        // in a box as wide as a label wraps at.
        const at = it.kind === "connector" ? board.labelPointOf(id) : null
        editBox = at ? Qt.rect(at.x - 108, at.y, 216, 0) : Qt.rect(it.x, it.y, it.w, it.h)
        editRotation = it.kind === "connector" ? 0 : it.rotation
        editor.font.pixelSize = it.kind === "text" ? it.fontSize : it.kind === "frame" ? 13
                              : it.kind === "connector" ? 16 : 18
        editor.text = it.text
        editingId = id
        recolorEditor()
        editor.forceActiveFocus()
        editor.selectAll()
    }

    // The words being typed take the color of what they are written on,
    // and change with it when it is recolored mid-sentence.
    function recolorEditor() {
        if (!editing)
            return
        const it = board.item(editingId)
        editor.color = it.kind === "text" ? inkOf(it.color) : it.kind === "frame" ? theme.accent
                     : it.kind === "postit" ? readable(paperOf(it.color)) : theme.foreground
    }
    Connections {
        target: board
        function onShownColorChanged() { view.recolorEditor() }
    }

    function commitEdit() {
        if (!editing)
            return
        const id = editingId, kind = editingKind
        editingId = 0
        // Text with nothing in it is nothing at all.
        if (kind === "text" && editor.text.trim() === "")
            board.removeItem(id)
        view.forceActiveFocus()
    }

    // --- Pointer -------------------------------------------------------------

    readonly property var handleList: {
        if (mode === "move" || editing || tool !== "select" || board.selectionLocked)
            return []
        // Several things selected are sized together, by the box around them.
        if (!board.selectedId) {
            if (board.groupCount < 2)
                return []
            const g = board.groupBounds
            const l = sx(g.x) - 3, t = sy(g.y) - 3, r = sx(g.x + g.width) + 3, bt = sy(g.y + g.height) + 3
            const cx = (l + r) / 2, cy = (t + bt) / 2
            const group = [{ x: l, y: t, corner: 0, group: true }, { x: r, y: t, corner: 1, group: true },
                           { x: l, y: bt, corner: 2, group: true }, { x: r, y: bt, corner: 3, group: true }]
            if (r - l >= 44)
                group.push({ x: cx, y: t, edge: "t", group: true }, { x: cx, y: bt, edge: "b", group: true })
            if (bt - t >= 44)
                group.push({ x: l, y: cy, edge: "l", group: true }, { x: r, y: cy, edge: "r", group: true })
            return group
        }
        const k = board.selectedKind
        if (k === "connector")
            return []
        if (k === "line")
            return [{ x: sx(board.selectionStart.x), y: sy(board.selectionStart.y), end: 0 },
                    { x: sx(board.selectionEnd.x), y: sy(board.selectionEnd.y), end: 1 }]
        // The corners of the shape as it is turned. Dragged, a handle
        // resizes; dragged with Alt held, it turns the shape instead.
        const b = board.selectedBox, rot = board.selectedRotation
        const l = sx(b.x) - 3, t = sy(b.y) - 3, r = sx(b.x + b.width) + 3, bt = sy(b.y + b.height) + 3
        const cx = (l + r) / 2, cy = (t + bt) / 2
        const at = (x, y, more) => {
            const p = spin(x, y, cx, cy, rot)
            return Object.assign({ x: p.x, y: p.y, rot: rot }, more)
        }
        // Text is as large as its words, so one handle scales the type.
        if (k === "text")
            return [at(r, bt, { corner: 3 })]
        const handles = [at(l, t, { corner: 0 }), at(r, t, { corner: 1 }),
                         at(l, bt, { corner: 2 }), at(r, bt, { corner: 3 })]
        // And one in the middle of each side, which resizes that way only.
        // A side too short to fit one between its corners goes without; the
        // side itself can still be dragged.
        if (r - l >= 44)
            handles.push(at(cx, t, { edge: "t" }), at(cx, bt, { edge: "b" }))
        if (bt - t >= 44)
            handles.push(at(l, cy, { edge: "l" }), at(r, cy, { edge: "r" }))
        return handles
    }

    // Hovering a shape shows a dot on each side; dragging from one connects.
    readonly property var dotList: {
        if (!hoverId || mode !== "" || tool !== "select" || editing)
            return []
        // Off the middle of each side of the shape as it is turned, so they
        // stay with its sides and its handles.
        const b = hoverBox, o = 16
        const l = sx(b.x), t = sy(b.y), r = sx(b.x + b.width), bt = sy(b.y + b.height)
        const cx = (l + r) / 2, cy = (t + bt) / 2
        return [spin(cx, t - o, cx, cy, hoverRotation), spin(r + o, cy, cx, cy, hoverRotation),
                spin(cx, bt + o, cx, cy, hoverRotation), spin(l - o, cy, cx, cy, hoverRotation)]
    }

    // Where a line from `from` to the pointer ends. With Shift held it is
    // kept to every eighth of a turn (level, upright, or a diagonal), the
    // end sliding along that direction as the pointer moves. Answers the
    // end, and the line's angle as it reads on screen: 0 level, 90 upright.
    function lineEnd(from, to, straight) {
        let end = to
        if (straight) {
            const step = Math.PI / 4
            const dir = Math.round(Math.atan2(to.y - from.y, to.x - from.x) / step) * step
            const ux = Math.cos(dir), uy = Math.sin(dir)
            const length = (to.x - from.x) * ux + (to.y - from.y) * uy
            // Level and upright lines come out exact, not a hair off.
            end = Qt.point(from.x + Math.round(ux * 1e6) / 1e6 * length,
                           from.y + Math.round(uy * 1e6) / 1e6 * length)
        }
        const degrees = -Math.atan2(end.y - from.y, end.x - from.x) * 180 / Math.PI
        return { x: end.x, y: end.y, angle: ((Math.round(degrees) % 180) + 180) % 180 }
    }

    function nearest(list, p, reach) {
        for (const h of list)
            if (Math.hypot(h.x - p.x, h.y - p.y) <= reach)
                return h
        return null
    }

    function boxOf(id) { return board.boundsOf(id) }

    // The shape hovered, or aimed at with a connection, as it is before it
    // is turned, and how far it is turned.
    function setBox(which, id) {
        const it = board.item(id)
        view[which + "Box"] = Qt.rect(it.x, it.y, it.w, it.h)
        view[which + "Rotation"] = it.rotation
    }

    // The side of the selected shape a point is on: l, r, t, or b, as the
    // shape has them before it is turned. Dragging a side resizes the shape
    // that way only. Text is as large as its words and a line has only ends,
    // so neither has sides to drag.
    function edgeAt(pt) {
        if (!board.selectedId || tool !== "select" || editing)
            return ""
        const k = board.selectedKind
        if (k === "connector" || k === "line" || k === "text")
            return ""
        const b = board.selectedBox, w = toWorld(pt), reach = 7 / zoom
        const p = spin(w.x, w.y, b.x + b.width / 2, b.y + b.height / 2, -board.selectedRotation)
        const alongX = p.x >= b.x - reach && p.x <= b.x + b.width + reach
        const alongY = p.y >= b.y - reach && p.y <= b.y + b.height + reach
        if (alongY && Math.abs(p.x - b.x) <= reach) return "l"
        if (alongY && Math.abs(p.x - b.x - b.width) <= reach) return "r"
        if (alongX && Math.abs(p.y - b.y) <= reach) return "t"
        if (alongX && Math.abs(p.y - b.y - b.height) <= reach) return "b"
        return ""
    }

    // The side a drag from a point would resize, and of which shape: a side
    // of the selected shape's box, or the outline of any shape under the
    // pointer, selected or not. Several shapes selected together are moved by
    // their outlines like anywhere else on them.
    function sideAt(pt) {
        if (tool !== "select" || editing)
            return null
        const own = edgeAt(pt)
        if (own)
            return { id: board.selectedId, edge: own, rotation: board.selectedRotation }
        const w = toWorld(pt), reach = 7 / zoom
        const id = board.itemAt(w.x, w.y, reach)
        // What is in a group is sized with the group, by the box around it.
        if (!id || (board.selectionCount > 1 && board.isSelected(id)) || board.item(id).group)
            return null
        const side = board.outlineSide(id, w.x, w.y, reach)
        return side ? { id: id, edge: side, rotation: board.item(id).rotation } : null
    }

    // The pointer says what a drag from here would do. A resize cursor
    // points the way the side or corner under it moves, which for a turned
    // shape is not the way it would on an upright one: the arrow is picked
    // from the four there are by the direction it has to show.
    function resizeCursor(degrees) {
        const a = ((degrees % 180) + 180) % 180
        return a < 22.5 || a >= 157.5 ? Qt.SizeHorCursor
             : a < 67.5 ? Qt.SizeFDiagCursor
             : a < 112.5 ? Qt.SizeVerCursor
             : Qt.SizeBDiagCursor
    }
    function edgeCursor(edge, rotation) {
        return resizeCursor(rotation + (edge === "t" || edge === "b" ? 90 : 0))
    }
    function handleCursor(handle) {
        if (handle.end !== undefined)
            return Qt.SizeAllCursor
        if (handle.edge)
            return edgeCursor(handle.edge, board.selectedRotation)
        return resizeCursor(board.selectedRotation + (handle.corner === 0 || handle.corner === 3 ? 45 : 135))
    }

    function updateHover(p) {
        if (tool !== "select" || editing || !pointerInside) {
            hoverId = 0
            hoverEdge = ""
            hoverHandle = null
            return
        }
        hoverHandle = nearest(handleList, pointer, 10)
        const over = hoverHandle ? null : sideAt(pointer)
        hoverEdge = over ? over.edge : ""
        hoverEdgeRotation = over ? over.rotation : 0
        // Reaching for a dot leaves the shape, so the dots stay while the
        // pointer is near it.
        hoverId = board.shapeAt(p.x, p.y, 28 / zoom)
        if (hoverId)
            setBox("hover", hoverId)
    }

    function press(m) {
        stopGlide()
        if (editing)
            commitEdit()
        view.forceActiveFocus()
        pointer = Qt.point(m.x, m.y)
        pressAt = pointer
        lastAt = pointer
        moved = false
        const p = toWorld(pointer)
        pressWorld = p
        if (m.button !== Qt.LeftButton || spaceHeld) {
            spaceTap = false
            mode = "pan"
            return
        }
        const shift = (m.modifiers & Qt.ShiftModifier) !== 0
        if (tool === "select") {
            const handle = nearest(handleList, pointer, 10)
            if (handle && handle.group) {
                const g = board.groupBounds, c = handle.corner, side = handle.edge || ""
                // The spot taken hold of on the box follows the pointer from
                // where it was, as on a single shape.
                const hx = side === "l" || (!side && !(c & 1)) ? g.x : side === "r" || (!side && (c & 1)) ? g.x + g.width : p.x
                const hy = side === "t" || (!side && !(c & 2)) ? g.y : side === "b" || (!side && (c & 2)) ? g.y + g.height : p.y
                grabOffset = Qt.point(hx - p.x, hy - p.y)
                activeHandle = handle
                startBox = g
                board.beginScale()
                mode = "scale"
                return
            }
            // Alt on any handle of a shape turns it about its middle, from
            // the angle it was taken hold of at. A frame stays upright.
            if (handle && handle.end === undefined && (m.modifiers & Qt.AltModifier)
                    && board.selectedKind !== "frame") {
                activeHandle = handle
                startBox = board.selectedBox
                startRotation = board.selectedRotation
                startAngle = Math.atan2(p.y - (startBox.y + startBox.height / 2),
                                        p.x - (startBox.x + startBox.width / 2))
                mode = "rotate"
                return
            }
            if (handle && !handle.edge) {
                activeHandle = handle
                startBox = board.selectedBox
                startRotation = board.selectedRotation
                startA = board.selectionStart
                startB = board.selectionEnd
                startFont = board.item(board.selectedId).fontSize
                mode = handle.end !== undefined ? "endpoint" : "resize"
                // A handle sits just outside its corner; the corner follows
                // the pointer from where it was, without jumping to it.
                if (mode === "resize") {
                    const b = startBox, c = handle.corner
                    const corner = spin((c & 1) ? b.x + b.width : b.x, (c & 2) ? b.y + b.height : b.y,
                                        b.x + b.width / 2, b.y + b.height / 2, startRotation)
                    grabOffset = Qt.point(corner.x - p.x, corner.y - p.y)
                }
                return
            }
            // A side of a shape that isn't selected yet selects it and
            // resizes it in the one drag; with Shift it is a click that adds
            // to the selection, as anywhere else on the shape.
            const over = handle ? { id: board.selectedId, edge: handle.edge } : sideAt(pointer)
            const side = over && (over.id === board.selectedId || !shift) ? over.edge : ""
            if (side) {
                if (over.id !== board.selectedId)
                    board.selectOnly(over.id)
                // The grabbed spot on the side follows the pointer from where
                // it was, like a corner does.
                const b = board.selectedBox, rot = board.selectedRotation
                const cx = b.x + b.width / 2, cy = b.y + b.height / 2
                const local = spin(p.x, p.y, cx, cy, -rot)
                const held = spin(side === "l" ? b.x : side === "r" ? b.x + b.width : local.x,
                                  side === "t" ? b.y : side === "b" ? b.y + b.height : local.y, cx, cy, rot)
                grabOffset = Qt.point(held.x - p.x, held.y - p.y)
                activeHandle = { edge: side }
                startBox = b
                startRotation = rot
                mode = "resize"
                return
            }
            if (nearest(dotList, pointer, 11)) {
                sourceId = hoverId
                targetId = 0
                mode = "connect"
                return
            }
            // A frame is taken hold of by its name. The open inside of one
            // that isn't selected is like the canvas: a drag there draws a
            // band to pick out what is in it, and a click selects the frame.
            const named = board.frameLabelAt(p.x, p.y, frameLabelHeight / zoom)
            const id = named || board.itemAt(p.x, p.y, 6 / zoom)
            bandFrame = 0
            // Something locked is like the canvas too, selected or not, so
            // a drag across a locked picture behind everything draws a band.
            const locked = id && board.item(id).locked
            if (id && !named && ((!board.isSelected(id) && board.item(id).kind === "frame") || locked)) {
                if (!shift)
                    board.clearSelection()
                bandAdd = shift
                bandRect = Qt.rect(0, 0, 0, 0)
                bandFrame = id
                mode = "band"
            } else if (id) {
                if (shift)
                    board.toggle(id)
                else if (!board.isSelected(id))
                    board.selectOnly(id)
                mode = "move"
            } else {
                if (!shift)
                    board.clearSelection()
                bandAdd = shift
                bandRect = Qt.rect(0, 0, 0, 0)
                mode = "band"
            }
        } else if (tool === "connect") {
            const id = board.shapeAt(p.x, p.y, 0)
            if (id) {
                sourceId = id
                targetId = 0
                mode = "connect"
            }
        } else if (tool === "text") {
            mode = "text"
        } else {
            drawId = 0
            mode = "draw"
        }
    }

    function drag(m) {
        altHeld = (m.modifiers & Qt.AltModifier) !== 0
        pointer = Qt.point(m.x, m.y)
        const p = toWorld(pointer)
        if (mode === "") {
            updateHover(p)
            return
        }
        // A press that barely moves is a click, not a drag.
        if (!moved && mode !== "pan" && Math.hypot(pointer.x - pressAt.x, pointer.y - pressAt.y) < 4)
            return
        const first = !moved
        moved = true
        const dx = pointer.x - lastAt.x, dy = pointer.y - lastAt.y
        lastAt = pointer
        const shift = (m.modifiers & Qt.ShiftModifier) !== 0

        if (mode === "pan") {
            camX += dx
            camY += dy
        } else if (mode === "move") {
            if (first) {
                board.checkpoint()
                board.beginMove()
                moveStart = board.movableBounds()
            }
            // Where the pointer alone would put the selection, and from
            // there onto whatever it lines up with nearby. Ctrl lets it go
            // exactly where it is put.
            const wantX = moveStart.x + (pointer.x - pressAt.x) / zoom
            const wantY = moveStart.y + (pointer.y - pressAt.y) / zoom
            let snap = { dx: 0, dy: 0, guides: [] }
            if (!(m.modifiers & Qt.ControlModifier))
                snap = board.snapOffset(wantX, wantY, moveStart.width, moveStart.height, 6 / zoom)
            const now = board.movableBounds()
            board.moveSelection(wantX + snap.dx - now.x, wantY + snap.dy - now.y)
            guides = snap.guides
        } else if (mode === "band") {
            bandRect = Qt.rect(Math.min(pressAt.x, pointer.x), Math.min(pressAt.y, pointer.y),
                               Math.abs(pointer.x - pressAt.x), Math.abs(pointer.y - pressAt.y))
            board.selectInRect(pressWorld.x, pressWorld.y, p.x - pressWorld.x, p.y - pressWorld.y, bandAdd)
        } else if (mode === "draw") {
            if (!drawId)
                drawId = tool === "icon" ? board.addIcon(iconName, pressWorld.x, pressWorld.y, 0, 0)
                                         : board.add(tool, pressWorld.x, pressWorld.y, 0, 0)
            let w = p.x - pressWorld.x, h = p.y - pressWorld.y
            if (tool === "line") {
                const end = lineEnd(pressWorld, p, shift)
                board.setGeometry(drawId, pressWorld.x, pressWorld.y, end.x - pressWorld.x, end.y - pressWorld.y)
                shownAngle = end.angle
                rotateCaught = shift
            } else {
                // Shift keeps it square, or a true circle.
                if (shift) {
                    const side = Math.max(Math.abs(w), Math.abs(h))
                    w = w < 0 ? -side : side
                    h = h < 0 ? -side : side
                }
                board.setGeometry(drawId, Math.min(pressWorld.x, pressWorld.x + w),
                                  Math.min(pressWorld.y, pressWorld.y + h), Math.abs(w), Math.abs(h))
            }
        } else if (mode === "resize") {
            if (first)
                board.checkpoint()
            const id = board.selectedId, b = startBox, c = activeHandle.corner, rot = startRotation
            const side = activeHandle.edge || ""
            const cx = b.x + b.width / 2, cy = b.y + b.height / 2
            if (board.selectedKind === "text") {
                const local = spin(p.x + grabOffset.x, p.y + grabOffset.y, cx, cy, -rot)
                board.setFontSize(id, Math.round(startFont * Math.max(0.1, (local.y - b.y) / Math.max(b.height, 1))))
                return
            }
            // The opposite corner stays where it is on the canvas. Measured
            // from it along the shape's own turned sides, the pointer gives
            // the new size, and the new middle is halfway between the two.
            // A side is held by the middle of the side across from it, and
            // changes only the width or only the height.
            const wide = side === "l" || side === "r", tall = side === "t" || side === "b"
            const anchor = spin(tall ? cx : side === "l" || (!side && !(c & 1)) ? b.x + b.width : b.x,
                                wide ? cy : side === "t" || (!side && !(c & 2)) ? b.y + b.height : b.y, cx, cy, rot)
            const along = spin(p.x + grabOffset.x, p.y + grabOffset.y, anchor.x, anchor.y, -rot)
            let dx = along.x - anchor.x, dy = along.y - anchor.y
            // The side or corner being dragged catches on the sides and
            // middles of the shapes around it, with guides to show which, so
            // a shape can be made to end where its neighbors do. A turned
            // shape's sides run at an angle to all that and are left alone,
            // and Ctrl lets any shape be sized freely.
            //
            // Shift keeps the shape's proportions. From a corner, the way the
            // pointer has gone furthest sets the size and the other follows;
            // from a side, the other way grows with it, evenly about the
            // middle. Only the side that leads catches on its neighbors.
            const keep = shift && b.width > 0 && b.height > 0
            let useX = !tall, useY = !wide
            if (keep && !tall && !wide) {
                useX = Math.abs(dx) / b.width >= Math.abs(dy) / b.height
                useY = !useX
            }
            let lines = []
            if (rot === 0 && !(m.modifiers & Qt.ControlModifier)) {
                const snap = board.snapEdges(anchor.x + dx, anchor.y + dy, useX, useY, 6 / zoom)
                dx += snap.dx
                dy += snap.dy
                lines = snap.guides
            }
            guides = lines
            let w = tall ? b.width : Math.max(8, Math.abs(dx)), h = wide ? b.height : Math.max(8, Math.abs(dy))
            if (keep) {
                let scale = wide ? w / b.width : tall ? h / b.height
                          : useX ? Math.abs(dx) / b.width : Math.abs(dy) / b.height
                scale = Math.max(scale, 8 / Math.min(b.width, b.height))
                w = b.width * scale
                h = b.height * scale
            }
            const mid = spin(anchor.x + (tall ? 0 : (dx < 0 ? -w : w) / 2),
                             anchor.y + (wide ? 0 : (dy < 0 ? -h : h) / 2), anchor.x, anchor.y, rot)
            board.setGeometry(id, mid.x - w / 2, mid.y - h / 2, w, h)
        } else if (mode === "scale") {
            if (first)
                board.checkpoint()
            const b = startBox, c = activeHandle.corner, side = activeHandle.edge || ""
            const wide = side === "l" || side === "r", tall = side === "t" || side === "b"
            // The side or corner across from the one held stays put; the box
            // never turns inside out, only down to a sliver.
            const leftHeld = side === "l" || (!side && !(c & 1)), topHeld = side === "t" || (!side && !(c & 2))
            const ax = leftHeld ? b.x + b.width : b.x, ay = topHeld ? b.y + b.height : b.y
            const dirX = leftHeld ? -1 : 1, dirY = topHeld ? -1 : 1
            let dx = p.x + grabOffset.x - ax, dy = p.y + grabOffset.y - ay
            const keep = shift && b.width > 0 && b.height > 0
            let useX = !tall, useY = !wide
            if (keep && !tall && !wide) {
                useX = Math.abs(dx) / b.width >= Math.abs(dy) / b.height
                useY = !useX
            }
            let lines = []
            if (!(m.modifiers & Qt.ControlModifier)) {
                const snap = board.snapEdges(ax + dx, ay + dy, useX, useY, 6 / zoom)
                dx += snap.dx
                dy += snap.dy
                lines = snap.guides
            }
            guides = lines
            let w = tall ? b.width : Math.max(8, dx * dirX), h = wide ? b.height : Math.max(8, dy * dirY)
            if (keep) {
                let scale = wide ? w / b.width : tall ? h / b.height : useX ? w / b.width : h / b.height
                scale = Math.max(scale, 8 / Math.max(1, Math.min(b.width, b.height)))
                w = b.width * scale
                h = b.height * scale
            }
            // From a side, the other way stays centred where it was.
            const x = tall ? b.x + (b.width - w) / 2 : dirX > 0 ? ax : ax - w
            const y = wide ? b.y + (b.height - h) / 2 : dirY > 0 ? ay : ay - h
            board.scaleSelectionTo(x, y, w, h)
        } else if (mode === "rotate") {
            if (first)
                board.checkpoint()
            // The shape turns by as much as the pointer has gone round its
            // middle. Shift turns in steps of 15 degrees.
            const b = startBox
            const swept = Math.atan2(p.y - (b.y + b.height / 2), p.x - (b.x + b.width / 2)) - startAngle
            let angle = startRotation + swept * 180 / Math.PI
            // Turning catches like moving does: on every eighth of a turn
            // (level, upright, and the diagonals between) and on the angle of
            // any other shape, once it is within five degrees. Ctrl lets it
            // turn freely.
            let caught = shift
            if (shift) {
                angle = Math.round(angle / 15) * 15
            } else if (!(m.modifiers & Qt.ControlModifier)) {
                const apart = (a, b) => Math.abs(((a - b) % 360 + 540) % 360 - 180)
                let nearest = Math.round(angle / 45) * 45, gap = apart(angle, nearest)
                for (const other of board.otherRotations()) {
                    if (apart(angle, other) < gap) {
                        nearest = other
                        gap = apart(angle, other)
                    }
                }
                caught = gap <= 5
                if (caught)
                    angle = nearest
            }
            rotateCaught = caught
            board.setRotation(board.selectedId, caught ? angle : Math.round(angle * 100) / 100)
            shownAngle = board.selectedRotation
        } else if (mode === "endpoint") {
            if (first)
                board.checkpoint()
            // The end held turns about the other one, kept straight with Shift.
            const fixed = activeHandle.end === 0 ? startB : startA
            const end = lineEnd(fixed, p, shift)
            if (activeHandle.end === 0)
                board.setGeometry(board.selectedId, end.x, end.y, fixed.x - end.x, fixed.y - end.y)
            else
                board.setGeometry(board.selectedId, fixed.x, fixed.y, end.x - fixed.x, end.y - fixed.y)
            shownAngle = end.angle
            rotateCaught = shift
        } else if (mode === "connect") {
            const id = board.shapeAt(p.x, p.y, 0)
            targetId = id === sourceId ? 0 : id
            if (targetId)
                setBox("target", targetId)
        }
    }

    function release(m) {
        pointer = Qt.point(m.x, m.y)
        const p = toWorld(pointer)
        const was = mode
        mode = ""
        guides = []
        if (was === "move") {
            board.endMove()
        } else if (was === "band" && !moved && bandFrame) {
            if (bandAdd)
                board.toggle(bandFrame)
            else
                board.selectOnly(bandFrame)
            bandFrame = 0
        } else if (was === "draw") {
            // A click drops the shape at a comfortable size around the pointer.
            if (!drawId && tool !== "line") {
                const w = tool === "rect" || tool === "rhombus" || tool === "arrow" ? 160 : tool === "postit" ? 150 : tool === "icon" ? 64
                        : tool === "frame" ? 480 : 120
                const h = tool === "rect" ? 100 : tool === "arrow" ? 80 : tool === "triangle" ? 110 : tool === "postit" ? 150
                        : tool === "icon" ? 64 : tool === "frame" ? 320 : 120
                drawId = tool === "icon" ? board.addIcon(iconName, p.x - w / 2, p.y - h / 2, w, h)
                                         : board.add(tool, p.x - w / 2, p.y - h / 2, w, h)
            }
            // A post-it is for writing on, so it is ready to be typed into.
            const stuck = tool === "postit" ? drawId : 0
            drawId = 0
            tool = "select"
            if (stuck)
                beginEdit(stuck)
        } else if (was === "text") {
            const id = board.add("text", p.x, p.y - 15, 0, 0)
            tool = "select"
            beginEdit(id)
        } else if (was === "connect") {
            if (targetId) {
                board.link(sourceId, targetId)
            } else if (moved && Math.hypot(pointer.x - pressAt.x, pointer.y - pressAt.y) > 40
                       && !board.shapeAt(p.x, p.y, 0)) {
                const id = board.linkToNew(sourceId, p.x, p.y)
                if (id)
                    beginEdit(id)
            }
            sourceId = 0
            targetId = 0
        }
        updateHover(p)
    }

    function doubleClick(m) {
        if (m.button !== Qt.LeftButton || tool !== "select")
            return
        const p = toWorld(Qt.point(m.x, m.y))
        mode = ""
        // A frame's name is renamed where it is; inside a frame, as on the
        // canvas, a double click writes.
        const named = board.frameLabelAt(p.x, p.y, frameLabelHeight / zoom)
        const hit = board.itemAt(p.x, p.y, 6 / zoom)
        // On something locked, as on a frame, a double click writes anew.
        const id = named || (hit && board.item(hit).kind !== "frame" && !board.item(hit).locked ? hit : 0)
        if (id)
            beginEdit(id)
        else
            beginEdit(board.add("text", p.x, p.y - 15, 0, 0))
    }

    // Alt is followed here too, so the pointer over a handle changes the
    // moment the key goes down, not only once the mouse next moves.
    Keys.onPressed: (event) => {
        if (event.key === Qt.Key_Space && !event.isAutoRepeat) {
            spaceHeld = true
            spaceTap = true
            event.accepted = true
        } else if (event.key === Qt.Key_Alt) {
            altHeld = true
        }
    }
    Keys.onReleased: (event) => {
        if (event.key === Qt.Key_Space && !event.isAutoRepeat) {
            spaceHeld = false
            // Only a press that began here counts: the Space that closed
            // the preview is let go over the canvas too.
            const tapped = spaceTap
            spaceTap = false
            if (tapped)
                spaceTapped()
            event.accepted = true
        } else if (event.key === Qt.Key_Alt) {
            altHeld = false
        }
    }
    onActiveFocusChanged: {
        if (!activeFocus) {
            spaceHeld = false
            spaceTap = false
            altHeld = false
        }
    }

    // --- The canvas ------------------------------------------------------------

    DotGrid {
        anchors.fill: parent
        offsetX: view.camX
        offsetY: view.camY
        // The grid halves or doubles as the zoom changes, so the dots are
        // never crowded and never sparse.
        step: {
            let s = 24 * view.zoom
            while (s < 14) s *= 2
            while (s > 56) s /= 2
            return s
        }
        dotSize: 2
        color: Qt.alpha(theme.foreground, theme.light ? 0.22 : 0.16)
    }

    Item {
        id: world
        x: view.camX
        y: view.camY
        scale: view.zoom
        transformOrigin: Item.TopLeft

        Repeater {
            model: board
            delegate: DelegateChooser {
                role: "kind"

                DelegateChoice {
                    roleValue: "rect"
                    Body {
                        id: rectBody
                        zoom: view.zoom
                        editingId: view.editingId
                        Rectangle {
                            anchors.fill: parent
                            z: -1
                            color: rectBody.paint
                            border.color: rectBody.ink
                            // A Rectangle's border is always solid; a dashed
                            // or dotted one is drawn over it.
                            border.width: rectBody.strokeStyle ? 0 : 2
                            radius: Math.min(theme.radius, width / 2, height / 2)
                        }
                        Shape {
                            anchors.fill: parent
                            z: -1
                            visible: rectBody.strokeStyle !== ""
                            preferredRendererType: Shape.CurveRenderer
                            ShapePath {
                                strokeColor: rectBody.ink
                                strokeWidth: 2
                                fillColor: "transparent"
                                strokeStyle: ShapePath.DashLine
                                dashPattern: view.dashesOf(rectBody.strokeStyle)
                                capStyle: rectBody.strokeStyle === "dashed" ? ShapePath.FlatCap : ShapePath.RoundCap
                                PathRectangle {
                                    x: 1
                                    y: 1
                                    width: Math.max(0, rectBody.width - 2)
                                    height: Math.max(0, rectBody.height - 2)
                                    radius: Math.max(0, Math.min(theme.radius, rectBody.width / 2, rectBody.height / 2) - 1)
                                }
                            }
                        }
                    }
                }

                DelegateChoice {
                    roleValue: "frame"
                    Body {
                        id: frameBody
                        objectName: "frame-" + itemId
                        zoom: view.zoom
                        editingId: view.editingId
                        showsLabel: false
                        // Beneath everything, even the connectors.
                        z: -1
                        Rectangle {
                            anchors.fill: parent
                            z: -1
                            color: Qt.tint(theme.background, Qt.alpha(frameBody.ink, frameBody.fill ? 0.16 : 0.035))
                            border.color: Qt.alpha(frameBody.ink, frameBody.fill ? 0.8 : 0.3)
                            border.width: frameBody.strokeStyle ? 0 : 1.5
                            radius: Math.min(theme.radius, width / 2, height / 2)
                        }
                        // Dashed or dotted, as on a rectangle.
                        Shape {
                            anchors.fill: parent
                            z: -1
                            visible: frameBody.strokeStyle !== ""
                            preferredRendererType: Shape.CurveRenderer
                            ShapePath {
                                strokeColor: Qt.alpha(frameBody.ink, frameBody.fill ? 0.8 : 0.3)
                                strokeWidth: 1.5
                                fillColor: "transparent"
                                strokeStyle: ShapePath.DashLine
                                dashPattern: view.dashesOf(frameBody.strokeStyle)
                                capStyle: frameBody.strokeStyle === "dashed" ? ShapePath.FlatCap : ShapePath.RoundCap
                                PathRectangle {
                                    x: 0.75
                                    y: 0.75
                                    width: Math.max(0, frameBody.width - 1.5)
                                    height: Math.max(0, frameBody.height - 1.5)
                                    radius: Math.max(0, Math.min(theme.radius, frameBody.width / 2, frameBody.height / 2) - 0.75)
                                }
                            }
                        }
                        // The name, above the top left corner, the same size at
                        // any zoom and cut short at the frame's width.
                        Text {
                            objectName: "frameName"
                            transformOrigin: Item.TopLeft
                            scale: 1 / view.zoom
                            y: -(view.frameLabelHeight - 4) / view.zoom
                            width: frameBody.width * view.zoom
                            visible: view.editingId !== frameBody.itemId
                            text: frameBody.label || qsTr("Frame")
                            elide: Text.ElideRight
                            color: frameBody.selected ? theme.accent : Qt.alpha(theme.foreground, 0.7)
                            font.pixelSize: 13
                        }
                    }
                }

                DelegateChoice {
                    roleValue: "ellipse"
                    Body {
                        id: ellipseBody
                        zoom: view.zoom
                        editingId: view.editingId
                        Shape {
                            anchors.fill: parent
                            z: -1
                            preferredRendererType: Shape.CurveRenderer
                            ShapePath {
                                strokeColor: ellipseBody.ink
                                strokeWidth: 2
                                fillColor: ellipseBody.paint
                                strokeStyle: ellipseBody.strokeStyle ? ShapePath.DashLine : ShapePath.SolidLine
                                dashPattern: view.dashesOf(ellipseBody.strokeStyle)
                                capStyle: ellipseBody.strokeStyle === "dotted" ? ShapePath.RoundCap : ShapePath.FlatCap
                                PathAngleArc {
                                    centerX: ellipseBody.width / 2
                                    centerY: ellipseBody.height / 2
                                    radiusX: Math.max(0, ellipseBody.width / 2 - 1)
                                    radiusY: Math.max(0, ellipseBody.height / 2 - 1)
                                    startAngle: 0
                                    sweepAngle: 360
                                }
                            }
                        }
                    }
                }

                DelegateChoice {
                    roleValue: "triangle"
                    Body {
                        id: triangleBody
                        zoom: view.zoom
                        editingId: view.editingId
                        // The words sit in the wide part of the triangle.
                        labelOffset: height / 6
                        labelWidth: width / 2
                        Shape {
                            anchors.fill: parent
                            z: -1
                            preferredRendererType: Shape.CurveRenderer
                            ShapePath {
                                strokeColor: triangleBody.ink
                                strokeWidth: 2
                                fillColor: triangleBody.paint
                                strokeStyle: triangleBody.strokeStyle ? ShapePath.DashLine : ShapePath.SolidLine
                                dashPattern: view.dashesOf(triangleBody.strokeStyle)
                                capStyle: triangleBody.strokeStyle === "dotted" ? ShapePath.RoundCap : ShapePath.FlatCap
                                joinStyle: ShapePath.RoundJoin
                                startX: triangleBody.width / 2
                                startY: 1
                                PathLine { x: triangleBody.width - 1; y: triangleBody.height - 1 }
                                PathLine { x: 1; y: triangleBody.height - 1 }
                                PathLine { x: triangleBody.width / 2; y: 1 }
                            }
                        }
                    }
                }

                DelegateChoice {
                    roleValue: "rhombus"
                    Body {
                        id: rhombusBody
                        zoom: view.zoom
                        editingId: view.editingId
                        // The words keep to the wide middle of the rhombus.
                        labelWidth: width / 2
                        Shape {
                            anchors.fill: parent
                            z: -1
                            preferredRendererType: Shape.CurveRenderer
                            ShapePath {
                                strokeColor: rhombusBody.ink
                                strokeWidth: 2
                                fillColor: rhombusBody.paint
                                strokeStyle: rhombusBody.strokeStyle ? ShapePath.DashLine : ShapePath.SolidLine
                                dashPattern: view.dashesOf(rhombusBody.strokeStyle)
                                capStyle: rhombusBody.strokeStyle === "dotted" ? ShapePath.RoundCap : ShapePath.FlatCap
                                joinStyle: ShapePath.RoundJoin
                                startX: rhombusBody.width / 2
                                startY: 1
                                PathLine { x: rhombusBody.width - 1; y: rhombusBody.height / 2 }
                                PathLine { x: rhombusBody.width / 2; y: rhombusBody.height - 1 }
                                PathLine { x: 1; y: rhombusBody.height / 2 }
                                PathLine { x: rhombusBody.width / 2; y: 1 }
                            }
                        }
                    }
                }

                DelegateChoice {
                    roleValue: "arrow"
                    Body {
                        id: arrowBody
                        // Where the head begins: it is as long as half the
                        // box's shorter side, so it stays an arrow at any size.
                        readonly property real neck: width - 1 - Math.min(width, height) / 2
                        zoom: view.zoom
                        editingId: view.editingId
                        // The words keep clear of the point.
                        labelWidth: width / 2
                        Shape {
                            anchors.fill: parent
                            z: -1
                            preferredRendererType: Shape.CurveRenderer
                            ShapePath {
                                strokeColor: arrowBody.ink
                                strokeWidth: 2
                                fillColor: arrowBody.paint
                                strokeStyle: arrowBody.strokeStyle ? ShapePath.DashLine : ShapePath.SolidLine
                                dashPattern: view.dashesOf(arrowBody.strokeStyle)
                                capStyle: arrowBody.strokeStyle === "dotted" ? ShapePath.RoundCap : ShapePath.FlatCap
                                joinStyle: ShapePath.RoundJoin
                                startX: 1
                                startY: arrowBody.height / 4
                                PathLine { x: arrowBody.neck; y: arrowBody.height / 4 }
                                PathLine { x: arrowBody.neck; y: 1 }
                                PathLine { x: arrowBody.width - 1; y: arrowBody.height / 2 }
                                PathLine { x: arrowBody.neck; y: arrowBody.height - 1 }
                                PathLine { x: arrowBody.neck; y: arrowBody.height * 3 / 4 }
                                PathLine { x: 1; y: arrowBody.height * 3 / 4 }
                                PathLine { x: 1; y: arrowBody.height / 4 }
                            }
                        }
                    }
                }

                DelegateChoice {
                    roleValue: "icon"
                    Body {
                        id: iconBody
                        required property string iconName
                        zoom: view.zoom
                        editingId: view.editingId
                        // Drawn square in the middle of its box, from the
                        // same 24 by 24 outline the menu and the files use.
                        Shape {
                            anchors.centerIn: parent
                            width: 24
                            height: 24
                            scale: Math.min(iconBody.width, iconBody.height) / 24
                            z: -1
                            preferredRendererType: Shape.CurveRenderer
                            ShapePath {
                                strokeColor: iconBody.ink
                                strokeWidth: 1.8
                                fillColor: "transparent"
                                capStyle: ShapePath.RoundCap
                                joinStyle: ShapePath.RoundJoin
                                PathSvg { path: board.iconPath(iconBody.iconName) }
                            }
                        }
                    }
                }

                DelegateChoice {
                    roleValue: "image"
                    Body {
                        id: imageBody
                        required property string imageName
                        zoom: view.zoom
                        editingId: view.editingId
                        showsLabel: false
                        // Stretched over its box, so it is sized as any
                        // shape is. Loaded off the window's thread, since a
                        // photo takes a moment to decode.
                        Image {
                            id: picture
                            anchors.fill: parent
                            z: -1
                            source: imageBody.imageName ? backend.imageFolder + "/" + imageBody.imageName : ""
                            fillMode: Image.Stretch
                            autoTransform: true
                            asynchronous: true
                            mipmap: true
                            // An SVG is drawn large enough to stay sharp when
                            // it is made big; a photo keeps its own size.
                            sourceSize: imageBody.imageName.endsWith(".svg") ? Qt.size(2048, 0) : undefined
                        }
                        // An image whose file is gone leaves its box.
                        Shape {
                            anchors.fill: parent
                            z: -1
                            visible: picture.status === Image.Error || picture.status === Image.Null
                            preferredRendererType: Shape.CurveRenderer
                            ShapePath {
                                strokeColor: imageBody.ink
                                strokeWidth: 2
                                fillColor: "transparent"
                                strokeStyle: ShapePath.DashLine
                                dashPattern: view.dashesOf("dashed")
                                PathRectangle { x: 1; y: 1; width: imageBody.width - 2; height: imageBody.height - 2 }
                            }
                        }
                    }
                }

                DelegateChoice {
                    roleValue: "postit"
                    Body {
                        id: postitBody
                        zoom: view.zoom
                        editingId: view.editingId
                        readonly property color paper: view.paperOf(fill)
                        labelColor: view.readable(paper)
                        // A soft shadow, as if it stood a little off the board.
                        Rectangle {
                            anchors.fill: parent
                            anchors.topMargin: 4
                            anchors.leftMargin: 2
                            anchors.rightMargin: -2
                            anchors.bottomMargin: -5
                            z: -2
                            color: Qt.alpha("black", theme.light ? 0.18 : 0.45)
                            radius: Math.min(2, theme.radius)
                        }
                        Rectangle {
                            anchors.fill: parent
                            z: -1
                            color: postitBody.paper
                            radius: Math.min(2, theme.radius)
                        }
                        // The gummed strip along the top.
                        Rectangle {
                            width: parent.width
                            height: Math.min(parent.height, 14)
                            z: -1
                            color: Qt.alpha("black", 0.08)
                            radius: Math.min(2, theme.radius)
                        }
                    }
                }

                DelegateChoice {
                    roleValue: "text"
                    Item {
                        id: note
                        required property int itemId
                        required property real ix
                        required property real iy
                        required property string label
                        required property string fill
                        required property int fontSize
                        required property bool selected
                        required property real rot
                        x: ix
                        y: iy
                        z: 1
                        rotation: rot
                        width: noteText.implicitWidth
                        height: noteText.implicitHeight

                        // The board hit-tests text by the size it is drawn at.
                        function report() {
                            board.setMeasuredSize(itemId, Math.max(noteText.implicitWidth, 12), noteText.implicitHeight)
                        }
                        Text {
                            id: noteText
                            text: note.label
                            font.pixelSize: note.fontSize
                            color: view.inkOf(note.fill)
                            visible: view.editingId !== note.itemId
                            onImplicitWidthChanged: note.report()
                            onImplicitHeightChanged: note.report()
                            Component.onCompleted: note.report()
                        }
                        Loader {
                            active: note.selected
                            sourceComponent: Rectangle {
                                transformOrigin: Item.TopLeft
                                scale: 1 / view.zoom
                                x: -3 / view.zoom
                                y: -3 / view.zoom
                                width: Math.max(note.width, 12) * view.zoom + 6
                                height: note.height * view.zoom + 6
                                color: "transparent"
                                border.color: theme.accent
                                border.width: 2
                                radius: Math.min(4, theme.radius)
                            }
                        }
                    }
                }

                DelegateChoice {
                    roleValue: "line"
                    Stroke { zoom: view.zoom; z: 1 }
                }

                DelegateChoice {
                    roleValue: "connector"
                    Stroke {
                        required property var bendPoints
                        required property string label
                        required property point labelAt
                        zoom: view.zoom
                        connector: true
                        bends: bendPoints
                        words: label
                        wordsAt: labelAt
                        editingId: view.editingId
                    }
                }
            }
        }

        TextEdit {
            id: editor
            objectName: "editor"
            z: 10
            visible: view.editing
            readonly property bool note: view.editingKind === "text"
            readonly property bool triangle: view.editingKind === "triangle"
            // A frame's name is written where it is shown, above the frame and
            // the same size at any zoom.
            readonly property bool name: view.editingKind === "frame"
            readonly property bool free: note || name
            readonly property real room: triangle || view.editingKind === "rhombus" || view.editingKind === "arrow" ? view.editBox.width / 2
                                                                                    : view.editBox.width - 16
            transformOrigin: Item.TopLeft
            scale: name ? 1 / view.zoom : 1
            x: free ? view.editBox.x : view.editBox.x + (view.editBox.width - room) / 2
            y: name ? view.editBox.y - (view.frameLabelHeight - 4) / view.zoom
             : note ? view.editBox.y
                    : view.editBox.y + (view.editBox.height - height) / 2 + (triangle ? view.editBox.height / 6 : 0)
            // Text is as wide as its words; a label wraps inside its shape.
            width: free ? undefined : room
            horizontalAlignment: free ? TextEdit.AlignLeft : TextEdit.AlignHCenter
            wrapMode: free ? TextEdit.NoWrap : TextEdit.Wrap
            selectionColor: theme.accent
            selectedTextColor: theme.accentForeground
            selectByMouse: true
            // Turned with the shape it is written on.
            transform: Rotation {
                origin.x: view.editBox.x + view.editBox.width / 2 - editor.x
                origin.y: view.editBox.y + view.editBox.height / 2 - editor.y
                angle: view.editRotation
            }
            // A label being written on a connection hides the line under it.
            Rectangle {
                z: -1
                visible: view.editingKind === "connector"
                anchors.fill: parent
                anchors.margins: -4
                color: theme.background
                border.color: theme.accent
                radius: Math.min(4, theme.radius)
            }
            onTextChanged: if (view.editing) board.setText(view.editingId, text)
            onActiveFocusChanged: if (!activeFocus) view.commitEdit()
            Keys.onEscapePressed: view.commitEdit()
            // Enter finishes; Shift+Enter starts a new line.
            Keys.onPressed: (event) => {
                if ((event.key === Qt.Key_Return || event.key === Qt.Key_Enter)
                        && !(event.modifiers & Qt.ShiftModifier)) {
                    event.accepted = true
                    view.commitEdit()
                }
            }
        }
    }

    // --- Guides, in screen coordinates -------------------------------------------

    // What is selected and locked is outlined over the board, with a lock
    // on its top corner that says why it has no handles. Both are drawn
    // above every shape, so one beside or over it never hides them, and the
    // lock sits on the outline it belongs to. One shape is outlined as it is
    // turned; several by the box around them.
    Rectangle {
        id: lockedOutline
        objectName: "lockedOutline"
        readonly property bool one: board.selectedId !== 0
        readonly property rect box: one ? board.selectedBox : board.selectionBounds
        visible: board.selectionLocked && !view.editing
        z: 20
        x: view.sx(box.x) - 3
        y: view.sy(box.y) - 3
        width: box.width * view.zoom + 6
        height: box.height * view.zoom + 6
        rotation: one ? board.selectedRotation : 0
        color: "transparent"
        border.color: theme.accent
        border.width: 2
        radius: Math.min(4, theme.radius)

        LockBadge {
            x: parent.width - width / 2
            y: -height / 2
            rotation: -lockedOutline.rotation
        }
    }

    Rectangle {
        visible: view.mode === "band" && view.moved
        x: view.bandRect.x
        y: view.bandRect.y
        width: view.bandRect.width
        height: view.bandRect.height
        color: Qt.alpha(theme.accent, 0.12)
        border.color: theme.accent
        border.width: 1
    }

    // How far the shape is turned, beside the pointer while it turns, and
    // lit when it has caught on an angle.
    Rectangle {
        objectName: "angle"
        visible: view.moved && (view.mode === "rotate" || view.mode === "endpoint"
                                || (view.mode === "draw" && view.tool === "line"))
        x: Math.min(view.pointer.x + 18, view.width - width - 8)
        y: Math.min(view.pointer.y + 18, view.height - height - 8)
        width: angleLabel.implicitWidth + 16
        height: angleLabel.implicitHeight + 8
        radius: Math.min(4, theme.radius)
        color: view.rotateCaught ? theme.accent : theme.background
        border.color: theme.accent
        Text {
            id: angleLabel
            objectName: "angleLabel"
            anchors.centerIn: parent
            color: view.rotateCaught ? theme.accentForeground : theme.foreground
            font.pixelSize: 13
            // Reads the language, so the number is written anew on a switch.
            text: translator.language, qsTr("%1°").arg(Math.round(view.shownAngle).toLocaleString(Qt.locale(), 'f', 0))
        }
    }

    // The box around several selected things, which sizes them together.
    Rectangle {
        objectName: "groupBox"
        visible: board.groupCount > 1 && view.tool === "select" && !view.editing
        x: Math.round(view.sx(board.groupBounds.x)) - 3
        y: Math.round(view.sy(board.groupBounds.y)) - 3
        width: board.groupBounds.width * view.zoom + 6
        height: board.groupBounds.height * view.zoom + 6
        color: "transparent"
        border.color: theme.accent
        border.width: 1
    }

    // What the dragged selection is lined up with.
    Repeater {
        model: view.guides
        delegate: Rectangle {
            required property var modelData
            readonly property bool upright: modelData.x1 === modelData.x2
            x: Math.round(view.sx(modelData.x1)) - (upright ? 0 : 6)
            y: Math.round(view.sy(modelData.y1)) - (upright ? 6 : 0)
            width: upright ? 1 : (modelData.x2 - modelData.x1) * view.zoom + 12
            height: upright ? (modelData.y2 - modelData.y1) * view.zoom + 12 : 1
            color: theme.accent
        }
    }

    Rectangle {
        visible: view.mode === "connect" && view.targetId !== 0
        x: view.sx(view.targetBox.x) - 5
        y: view.sy(view.targetBox.y) - 5
        width: view.targetBox.width * view.zoom + 10
        height: view.targetBox.height * view.zoom + 10
        rotation: view.targetRotation
        color: Qt.alpha(theme.accent, 0.1)
        border.color: theme.accent
        border.width: 2
        radius: Math.min(4, theme.radius)
    }

    Rectangle {
        id: preview
        visible: view.mode === "connect" && view.moved
        readonly property point from: {
            if (!visible)
                return Qt.point(0, 0)
            const w = view.toWorld(view.pointer)
            return view.toScreen(board.edgePoint(view.sourceId, w.x, w.y))
        }
        x: from.x
        y: from.y - 1
        width: Math.hypot(view.pointer.x - from.x, view.pointer.y - from.y)
        height: 2
        radius: 1
        color: theme.accent
        antialiasing: true
        transformOrigin: Item.Left
        rotation: Math.atan2(view.pointer.y - from.y, view.pointer.x - from.x) * 180 / Math.PI
    }

    Repeater {
        model: view.dotList
        delegate: Rectangle {
            required property var modelData
            readonly property bool near: Math.hypot(modelData.x - view.pointer.x, modelData.y - view.pointer.y) <= 11
            // A true circle, whatever the theme's corners.
            width: near ? 14 : 9
            height: width
            radius: width / 2
            x: modelData.x - width / 2
            y: modelData.y - height / 2
            color: near ? theme.accent : theme.background
            border.color: theme.accent
            border.width: 2
            Behavior on width { NumberAnimation { duration: 80 } }
        }
    }

    Repeater {
        model: view.handleList
        delegate: Rectangle {
            required property var modelData
            width: 10
            height: 10
            x: modelData.x - 5
            y: modelData.y - 5
            rotation: modelData.rot || 0
            // Round for the ends of a line.
            radius: modelData.end !== undefined ? 5 : Math.min(2, theme.radius)
            color: theme.background
            border.color: theme.accent
            border.width: 2
        }
    }

    MouseArea {
        id: input
        objectName: "input"
        anchors.fill: parent
        acceptedButtons: Qt.LeftButton | Qt.MiddleButton | Qt.RightButton
        hoverEnabled: true
        preventStealing: true
        cursorShape: view.mode === "pan" ? Qt.ClosedHandCursor
                   : view.spaceHeld ? Qt.OpenHandCursor
                   : view.tool === "text" ? Qt.IBeamCursor
                   : view.tool !== "select" ? Qt.CrossCursor
                   : view.mode === "move" && view.moved ? Qt.SizeAllCursor
                   : view.mode === "resize" && view.activeHandle.edge
                     ? view.edgeCursor(view.activeHandle.edge, board.selectedRotation)
                   : view.mode === "rotate" ? Qt.ClosedHandCursor
                   : view.mode === "resize" || view.mode === "endpoint" || view.mode === "scale"
                     ? view.handleCursor(view.activeHandle)
                   : view.mode === "" && view.hoverHandle && view.altHeld && view.hoverHandle.end === undefined
                     && !view.hoverHandle.group && board.selectedKind !== "frame"
                     ? Qt.OpenHandCursor
                   : view.mode === "" && view.hoverHandle ? view.handleCursor(view.hoverHandle)
                   : view.mode === "" && view.hoverEdge ? view.edgeCursor(view.hoverEdge, view.hoverEdgeRotation)
                   : Qt.ArrowCursor

        onPressed: (mouse) => view.press(mouse)
        onPositionChanged: (mouse) => view.drag(mouse)
        onReleased: (mouse) => view.release(mouse)
        onDoubleClicked: (mouse) => view.doubleClick(mouse)
        onEntered: view.pointerInside = true
        onExited: {
            view.pointerInside = false
            if (view.mode === "") {
                view.hoverId = 0
                view.hoverEdge = ""
                view.hoverHandle = null
            }
        }

        // A mouse wheel zooms on the pointer; two fingers on a touchpad pan,
        // and zoom with Ctrl held.
        onWheel: (wheel) => {
            const at = Qt.point(wheel.x, wheel.y)
            // A touchpad is known by its scroll phase, not by its pixel delta:
            // a slow stroke carries less than a pixel per event, and Qt reports
            // that as a zero pixel delta beside a nonzero angle delta, which
            // used to read as a mouse wheel and zoomed in the middle of a pan.
            const touchpad = wheel.phase !== Qt.NoScrollPhase
                || wheel.device.type === PointerDevice.TouchPad
                || wheel.pixelDelta.x !== 0 || wheel.pixelDelta.y !== 0
            if (!touchpad || (wheel.modifiers & Qt.ControlModifier))
                view.stopGlide()
            if (wheel.modifiers & Qt.ControlModifier) {
                if (touchpad)
                    view.zoomAt(at, Math.exp(view.fingerDelta(wheel).y * theme.scrollFactor * 0.008), false)
                else
                    view.zoomAt(at, Math.pow(1.25, wheel.angleDelta.y / 120), true)
            } else if (touchpad) {
                view.fingerPan(wheel)
            } else if (wheel.modifiers & Qt.ShiftModifier) {
                view.camX += (wheel.angleDelta.y || wheel.angleDelta.x) / 2
            } else if (wheel.angleDelta.y !== 0) {
                view.zoomAt(at, Math.pow(1.25, wheel.angleDelta.y / 120), true)
            } else {
                view.camX += wheel.angleDelta.x / 2
            }
        }
    }

    // A pinch zooms on the pointer.
    PinchHandler {
        target: null
        onActiveChanged: if (active) view.stopGlide()
        onScaleChanged: (delta) => view.zoomAt(centroid.position, delta, false)
    }

    // Moving the two fingers together while pinching still pans: a touchpad
    // decides for itself whether two fingers scroll or pinch, and a pan it
    // took for a pinch must not turn into nothing but a wobbling zoom.
    PinchPan {
        anchors.fill: parent
        onMoved: (dx, dy) => {
            view.stopGlide()
            view.moveCamera(view.camX + dx, view.camY + dy)
        }
    }

    // --- Delegates ---------------------------------------------------------------

    // What a rectangle, a circle, and a triangle share: a place, a label, and
    // the outline that shows they are selected.
    component Body: Item {
        id: body
        required property int itemId
        required property real ix
        required property real iy
        required property real iw
        required property real ih
        required property string label
        required property string fill
        required property bool selected
        required property real rot
        required property string strokeStyle
        property real zoom: 1
        property int editingId: 0
        property color labelColor: theme.foreground
        property bool showsLabel: true
        property real labelOffset: 0
        property real labelWidth: width - 16
        // A colored shape is tinted with its color, over the background so it
        // hides what is behind it and its label reads in any theme.
        readonly property color ink: fill ? theme.colors[fill] : theme.foreground
        readonly property color paint: Qt.tint(theme.background, Qt.alpha(ink, fill ? 0.28 : 0.06))
        x: ix
        y: iy
        z: 1
        width: iw
        height: ih
        rotation: rot

        Text {
            anchors.centerIn: parent
            anchors.verticalCenterOffset: body.labelOffset
            width: Math.max(0, body.labelWidth)
            visible: body.showsLabel && body.editingId !== body.itemId
            text: body.label
            color: body.labelColor
            font.pixelSize: 18
            horizontalAlignment: Text.AlignHCenter
            wrapMode: Text.Wrap
        }

        // Drawn at the inverse of the zoom, so the outline is two pixels
        // wide however far in or out the canvas is.
        Loader {
            active: body.selected
            sourceComponent: Rectangle {
                transformOrigin: Item.TopLeft
                scale: 1 / body.zoom
                x: -3 / body.zoom
                y: -3 / body.zoom
                width: body.width * body.zoom + 6
                height: body.height * body.zoom + 6
                color: "transparent"
                border.color: theme.accent
                border.width: 2
                radius: Math.min(4, theme.radius)
            }
        }
    }

    component LockBadge: Rectangle {
        id: badge
        objectName: "lockBadge"
        width: 22
        height: 22
        radius: Math.min(4, theme.radius)
        color: theme.accent
        Shape {
            anchors.centerIn: parent
            width: 24
            height: 24
            scale: 0.66
            preferredRendererType: Shape.CurveRenderer
            ShapePath {
                strokeColor: theme.accentForeground
                strokeWidth: 2
                fillColor: "transparent"
                capStyle: ShapePath.RoundCap
                joinStyle: ShapePath.RoundJoin
                PathSvg { path: "M8 11 V8 A4 4 0 0 1 16 8 V11 M6 11 H18 V20 H6 Z" }
            }
        }
    }

    // A line or a connector: one thin rectangle turned to run from end to
    // end, so following a moving shape is a rotation, not a redraw.
    component Stroke: Item {
        id: stroke
        required property int itemId
        required property real x1
        required property real y1
        required property real x2
        required property real y2
        required property string fill
        required property bool selected
        required property string strokeStyle
        required property string arrowStyle
        property real zoom: 1
        property bool connector: false
        // The corners of a connection that bends, ends included, in canvas
        // coordinates; empty for one that runs straight.
        property var bends: []
        readonly property bool bent: bends.length > 2
        // A connection's label, and where it sits on the canvas.
        property string words: ""
        property point wordsAt
        property int editingId: 0
        // A bent connection is drawn as it runs, from where it starts.
        readonly property var course: bent ? bends.map(p => Qt.point(p.x - x1, p.y - y1)) : []
        function pieceLength(a, b) { return Math.hypot(b.x - a.x, b.y - a.y) }
        readonly property real firstPiece: bent ? pieceLength(course[0], course[1]) : length
        readonly property real lastPiece: bent ? pieceLength(course[course.length - 2], course[course.length - 1]) : length
        // A connection points at the shape it was drawn to, at the one it
        // was drawn from, or at neither. The line stops inside an arrow's
        // head, so the tip stays sharp.
        readonly property bool headAtEnd: connector && arrowStyle === "" && lastPiece > 14
        readonly property bool headAtStart: connector && arrowStyle === "start" && firstPiece > 14
        readonly property real from: connector && arrowStyle === "start" ? Math.min(6, length) : 0
        readonly property real to: Math.max(from, length - (connector && arrowStyle === "" ? 6 : 0))
        readonly property real length: Math.hypot(x2 - x1, y2 - y1)
        readonly property color ink: fill ? theme.colors[fill] : theme.foreground
        // Where each head is and which way it points, in the stroke's own
        // coordinates: a straight stroke is turned to run along x.
        function angleOf(a, b) { return Math.atan2(b.y - a.y, b.x - a.x) * 180 / Math.PI }
        readonly property point endTip: bent ? course[course.length - 1] : Qt.point(length, 0)
        readonly property real endAngle: bent ? angleOf(course[course.length - 2], course[course.length - 1]) : 0
        readonly property point startTip: bent ? course[0] : Qt.point(0, 0)
        readonly property real startAngle: bent ? angleOf(course[0], course[1]) : 0
        // The bent line, pulled back inside a head at either end.
        function pulledBack(points) {
            const out = points.slice()
            const pull = (at, toward) => {
                const d = pieceLength(out[at], out[toward])
                const k = d > 0 ? Math.min(6, d) / d : 0
                out[at] = Qt.point(out[at].x + (out[toward].x - out[at].x) * k,
                                   out[at].y + (out[toward].y - out[at].y) * k)
            }
            if (connector && arrowStyle === "" && out.length > 1)
                pull(out.length - 1, out.length - 2)
            if (connector && arrowStyle === "start" && out.length > 1)
                pull(0, 1)
            return out
        }
        x: x1
        y: y1
        rotation: bent ? 0 : Math.atan2(y2 - y1, x2 - x1) * 180 / Math.PI
        transformOrigin: Item.TopLeft

        // A bent connection: its highlight when selected, and its line.
        Shape {
            visible: stroke.bent
            preferredRendererType: Shape.CurveRenderer
            ShapePath {
                strokeColor: stroke.selected ? Qt.alpha(theme.accent, 0.45) : "transparent"
                strokeWidth: 2 + 8 / stroke.zoom
                fillColor: "transparent"
                capStyle: ShapePath.RoundCap
                joinStyle: ShapePath.RoundJoin
                PathPolyline { path: stroke.course }
            }
            ShapePath {
                strokeColor: stroke.ink
                strokeWidth: 2
                fillColor: "transparent"
                strokeStyle: stroke.strokeStyle ? ShapePath.DashLine : ShapePath.SolidLine
                dashPattern: view.dashesOf(stroke.strokeStyle)
                capStyle: stroke.strokeStyle === "dashed" ? ShapePath.FlatCap : ShapePath.RoundCap
                joinStyle: ShapePath.MiterJoin
                PathPolyline { path: stroke.pulledBack(stroke.course) }
            }
        }

        Rectangle {
            visible: stroke.selected && !stroke.bent
            x: -3 / stroke.zoom
            width: stroke.length + 6 / stroke.zoom
            height: 2 + 8 / stroke.zoom
            y: -height / 2
            radius: height / 2
            color: Qt.alpha(theme.accent, 0.45)
        }
        Rectangle {
            visible: stroke.strokeStyle === "" && !stroke.bent
            x: stroke.from
            width: stroke.to - stroke.from
            height: 2
            y: -1
            radius: 1
            color: stroke.ink
            antialiasing: true
        }
        Shape {
            visible: stroke.strokeStyle !== "" && !stroke.bent
            preferredRendererType: Shape.CurveRenderer
            ShapePath {
                strokeColor: stroke.ink
                strokeWidth: 2
                fillColor: "transparent"
                strokeStyle: ShapePath.DashLine
                dashPattern: view.dashesOf(stroke.strokeStyle)
                capStyle: stroke.strokeStyle === "dashed" ? ShapePath.FlatCap : ShapePath.RoundCap
                startX: stroke.from
                startY: 0
                PathLine { x: stroke.to; y: 0 }
            }
        }
        Shape {
            visible: stroke.headAtEnd
            x: stroke.endTip.x
            y: stroke.endTip.y
            rotation: stroke.endAngle
            transformOrigin: Item.TopLeft
            preferredRendererType: Shape.CurveRenderer
            ShapePath {
                strokeColor: "transparent"
                fillColor: stroke.ink
                startX: 0
                startY: 0
                PathLine { x: -13; y: -6 }
                PathLine { x: -13; y: 6 }
                PathLine { x: 0; y: 0 }
            }
        }
        // The label, upright whichever way the line runs, on the board's
        // own color so the line doesn't run through the words. Where it
        // sits is carried into the stroke's turned coordinates.
        Rectangle {
            id: wordsBox
            objectName: "connectionLabel"
            readonly property real turn: -stroke.rotation * Math.PI / 180
            readonly property real dx: stroke.wordsAt.x - stroke.x1
            readonly property real dy: stroke.wordsAt.y - stroke.y1
            visible: stroke.connector && stroke.words !== "" && stroke.editingId !== stroke.itemId
            z: 2
            x: dx * Math.cos(turn) - dy * Math.sin(turn) - width / 2
            y: dx * Math.sin(turn) + dy * Math.cos(turn) - height / 2
            rotation: -stroke.rotation
            width: wordsText.width + 12
            height: wordsText.implicitHeight + 6
            radius: Math.min(4, theme.radius)
            color: theme.background
            border.color: stroke.selected ? theme.accent : "transparent"
            border.width: 2 / stroke.zoom
            Text {
                id: wordsText
                anchors.centerIn: parent
                width: Math.min(implicitWidth, 200)
                text: stroke.words
                color: theme.foreground
                font.pixelSize: 16
                horizontalAlignment: Text.AlignHCenter
                wrapMode: Text.Wrap
            }
        }

        Shape {
            visible: stroke.headAtStart
            x: stroke.startTip.x
            y: stroke.startTip.y
            rotation: stroke.startAngle
            transformOrigin: Item.TopLeft
            preferredRendererType: Shape.CurveRenderer
            ShapePath {
                strokeColor: "transparent"
                fillColor: stroke.ink
                startX: 0
                startY: 0
                PathLine { x: 13; y: -6 }
                PathLine { x: 13; y: 6 }
                PathLine { x: 0; y: 0 }
            }
        }
    }
}
