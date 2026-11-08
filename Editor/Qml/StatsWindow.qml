pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import "components" as C

// Painel flutuante de telemetria. Os passes GPU chegam agrupados pelo FGpuProfiler:
// cada linha principal e um escopo de frame e seus filhos sao timestamps de subpasses.
Rectangle {
    id: root
    required property var statsModel
    required property var statsWindow

    color: C.Theme.bg
    border.color: C.Theme.windowBorder
    border.width: 1
    implicitWidth: 880
    implicitHeight: 760

    readonly property color cardBg: C.Theme.cardBg
    readonly property color borderColor: C.Theme.borderColor
    readonly property color divider: C.Theme.divider
    readonly property color textPrimary: C.Theme.textPrimary
    readonly property color textNormal: C.Theme.textNormal
    readonly property color textSecondary: C.Theme.textSecondary
    readonly property color textMuted: C.Theme.textMuted
    readonly property color blue: C.Theme.blue
    readonly property color green: C.Theme.green
    readonly property color amber: C.Theme.amber
    readonly property color warn: C.Theme.warn
    property var expandedPasses: ({})
    property var expandedVram: ({})
    property var gpuTimingSnapshot: []
    property bool passInteractionActive: false

    function formatMs(value) {
        return Number(value).toFixed(2).replace(".", ",") + " ms"
    }

    function passExpanded(name, index) {
        if (expandedPasses[name] !== undefined)
            return expandedPasses[name]
        return index < 4
    }

    function setPassExpanded(name, expanded) {
        var next = {}
        for (var key in expandedPasses)
            next[key] = expandedPasses[key]
        next[name] = expanded
        expandedPasses = next
    }

    // Mesmo par de funcoes dos passes, para as categorias de VRAM. Persistir por NOME e o que
    // faz o estado sobreviver ao vramBreakdown ser reconstruido a cada refresh: o delegate e
    // recriado, a chave nao. Default recolhido — a lista de categorias e a leitura principal,
    // e abrir tudo empurraria o resto do painel p/ fora da tela.
    function vramExpanded(name) {
        return expandedVram[name] === true
    }

    function setVramExpanded(name, expanded) {
        var next = {}
        for (var key in expandedVram)
            next[key] = expandedVram[key]
        next[name] = expanded
        expandedVram = next
    }

    function refreshGpuTimingSnapshot() {
        if (!passInteractionActive)
            gpuTimingSnapshot = statsModel.gpuTimings
    }

    Component.onCompleted: refreshGpuTimingSnapshot()

    // Os valores do profiler ja usam EMA. Um snapshot local a 10 Hz mantem a leitura fluida sem
    // reconstruir os delegates a cada frame — importante para hover, clique e animacao.
    // Esta arvore tem cadencia propria: nao depende do sinal amplo das demais telemetrias.
    Timer {
        interval: 100
        repeat: true
        running: true
        onTriggered: root.refreshGpuTimingSnapshot()
    }

    function passAccent(name, asyncPass) {
        if (asyncPass)
            return green
        if (name.indexOf("NRD") >= 0 || name.indexOf("DLSS") >= 0)
            return blue
        if (name.indexOf("Sombra") >= 0 || name.indexOf("Z-") >= 0)
            return amber
        if (name.indexOf("ReSTIR") >= 0 || name.indexOf("Reflex") >= 0)
            return "#b48cff"
        return green
    }

    component Card: Rectangle {
        radius: C.Theme.radiusCard
        color: root.cardBg
        border.color: root.borderColor
        border.width: 1
    }

    component MicroBar: Rectangle {
        property real value: 0
        property color fillColor: root.green
        height: 5
        radius: 2.5
        color: C.Theme.controlBg
        Rectangle {
            width: parent.width * Math.max(0, Math.min(1, parent.value))
            height: parent.height
            radius: parent.radius
            color: parent.fillColor
            Behavior on width { NumberAnimation { duration: 180; easing.type: Easing.OutCubic } }
        }
    }

    C.FramelessTitleBar {
        id: titleBar
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: parent.top
        height: 48
        windowBridge: root.statsWindow
        title: "Mini Profiler"
        subtitle: root.statsModel.gpuName
        iconName: "stats"
        iconColor: root.blue
        showMaximize: false
    }

    Flickable {
        id: scroll
        anchors.top: titleBar.bottom
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        anchors.margins: 14
        anchors.topMargin: 12
        anchors.rightMargin: 6
        readonly property int scrollGutter: 16
        contentWidth: width - scrollGutter
        contentHeight: contentCol.implicitHeight + 2
        clip: true
        boundsBehavior: Flickable.StopAtBounds
        ScrollBar.vertical: ThinScrollBar {
            // Fica no gutter entre o card e a borda da janela, sem cobrir o conteudo.
            width: thickness
        }

        Column {
            id: contentCol
            width: scroll.width - scroll.scrollGutter
            spacing: 10

            // Resumo de frame e memoria ficam lado a lado para leitura imediata.
            Row {
                width: parent.width
                height: 142
                spacing: 10

                Card {
                    width: Math.floor((parent.width - parent.spacing) * 0.39)
                    height: parent.height

                    Text {
                        x: 16; y: 14
                        text: "FRAME GPU"
                        color: root.textMuted
                        font.family: C.Theme.fontFamily
                        font.pixelSize: 9
                        font.weight: Font.DemiBold
                        font.letterSpacing: 1.1
                    }
                    Text {
                        x: 16; y: 37
                        text: root.statsModel.gpuFrameText
                        color: root.textPrimary
                        font.family: C.Theme.fontNum
                        font.pixelSize: 26
                        font.weight: Font.DemiBold
                    }
                    Text {
                        anchors.right: parent.right
                        anchors.rightMargin: 16
                        y: 46
                        text: root.statsModel.gpuFrameMs > 0
                              ? (1000.0 / root.statsModel.gpuFrameMs).toFixed(0) + " FPS GPU"
                              : "— FPS GPU"
                        color: root.statsModel.gpuFrameMs <= 16.67 ? root.green : root.warn
                        font.family: C.Theme.fontNum
                        font.pixelSize: 11
                    }
                    MicroBar {
                        x: 16; y: 82
                        width: parent.width - 32
                        value: root.statsModel.gpuFrameMs / 16.67
                        fillColor: root.statsModel.gpuFrameMs <= 16.67 ? root.green : root.warn
                    }
                    Text {
                        x: 16; y: 99
                        text: "CPU  " + root.formatMs(root.statsModel.frameTimeMs)
                        color: root.textSecondary
                        font.family: C.Theme.fontNum
                        font.pixelSize: 10
                    }
                    Text {
                        anchors.right: parent.right
                        anchors.rightMargin: 16
                        y: 99
                        text: root.statsModel.gpuFrameMs <= 16.67
                              ? "+" + root.formatMs(16.67 - root.statsModel.gpuFrameMs) + " livres"
                              : root.formatMs(root.statsModel.gpuFrameMs - 16.67) + " acima"
                        color: root.statsModel.gpuFrameMs <= 16.67 ? root.textMuted : root.warn
                        font.family: C.Theme.fontNum
                        font.pixelSize: 10
                    }
                }

                Card {
                    width: parent.width - x
                    height: parent.height

                    Text {
                        x: 16; y: 14
                        text: "VRAM DO PROCESSO"
                        color: root.textMuted
                        font.family: C.Theme.fontFamily
                        font.pixelSize: 9
                        font.weight: Font.DemiBold
                        font.letterSpacing: 1.1
                    }
                    Text {
                        x: 16; y: 37
                        text: root.statsModel.vramUsageText
                        color: root.statsModel.vramOverBudget ? root.warn : root.blue
                        font.family: C.Theme.fontNum
                        font.pixelSize: 24
                        font.weight: Font.DemiBold
                    }
                    Rectangle {
                        anchors.right: parent.right
                        anchors.rightMargin: 16
                        y: 18
                        width: budgetLabel.implicitWidth + 16
                        height: 22
                        radius: 11
                        color: root.statsModel.vramOverBudget ? "#36251d" : C.Theme.blueBg
                        border.color: root.statsModel.vramOverBudget ? root.warn : C.Theme.blueBorder
                        Text {
                            id: budgetLabel
                            anchors.centerIn: parent
                            text: Math.round(root.statsModel.vramBudgetFrac * 100) + "% DO BUDGET"
                            color: root.statsModel.vramOverBudget ? root.warn : root.blue
                            font.family: C.Theme.fontNum
                            font.pixelSize: 9
                            font.weight: Font.DemiBold
                        }
                    }
                    MicroBar {
                        x: 16; y: 82
                        width: parent.width - 32
                        value: root.statsModel.vramBudgetFrac
                        fillColor: root.statsModel.vramOverBudget || root.statsModel.vramBudgetFrac > 0.85
                                   ? root.warn : root.blue
                    }
                    Text {
                        x: 16; y: 101
                        width: parent.width - 32
                        text: root.statsModel.vramOverBudget
                              ? "Acima do budget do OS — possível paginação para RAM"
                              : "Budget dinâmico do OS  ·  GPU com " + root.statsModel.vramText + " dedicados"
                        elide: Text.ElideRight
                        color: root.statsModel.vramOverBudget ? root.warn : root.textMuted
                        font.family: C.Theme.fontFamily
                        font.pixelSize: 10
                    }
                }
            }

            Row {
                id: mainRow
                width: parent.width
                height: Math.max(gpuCard.height, sideColumn.implicitHeight)
                spacing: 10

                // O bloco principal prioriza tempo de GPU e expande os subpasses in-place.
                Card {
                    id: gpuCard
                    width: Math.floor((parent.width - parent.spacing) * 0.65)
                    height: Math.max(430, gpuRows.implicitHeight + 78)

                    Text {
                        x: 16; y: 15
                        text: "GPU POR PASSE"
                        color: root.textPrimary
                        font.family: C.Theme.fontFamily
                        font.pixelSize: 12
                        font.weight: Font.DemiBold
                    }
                    Text {
                        x: 16; y: 35
                        text: "Clique para expandir  ·  EMA dos timestamps"
                        color: root.textMuted
                        font.family: C.Theme.fontFamily
                        font.pixelSize: 9
                    }
                    Text {
                        anchors.right: parent.right
                        anchors.rightMargin: 16
                        y: 17
                        text: root.statsModel.gpuFrameText
                        color: root.textSecondary
                        font.family: C.Theme.fontNum
                        font.pixelSize: 10
                    }

                    Column {
                        id: gpuRows
                        x: 12; y: 59
                        width: parent.width - 24
                        spacing: 3

                        Repeater {
                            model: root.gpuTimingSnapshot
                            delegate: Item {
                                id: passRow
                                required property var modelData
                                required property int index
                                readonly property bool expandable: passRow.modelData.hasChildren === true
                                property bool expanded: expandable && root.passExpanded(passRow.modelData.name,
                                                                                         passRow.index)
                                readonly property color accent: root.passAccent(passRow.modelData.name,
                                                                                 passRow.modelData.async === true)
                                width: gpuRows.width
                                height: 37 + (expanded ? childRows.implicitHeight + 7 : 0)

                                Behavior on height { NumberAnimation { duration: 130; easing.type: Easing.OutCubic } }

                                Rectangle {
                                    x: 0; y: 7
                                    width: 3; height: 20; radius: 1.5
                                    color: passRow.accent
                                }

                                Text {
                                    x: 11; y: 6
                                    width: 14
                                    visible: passRow.expandable
                                    text: passRow.expanded ? "−" : "+"
                                    color: root.textMuted
                                    font.family: C.Theme.fontNum
                                    font.pixelSize: 11
                                }
                                Text {
                                    x: passRow.expandable ? 28 : 11
                                    y: 5
                                    width: parent.width - x - 116
                                    text: passRow.modelData.name
                                    elide: Text.ElideRight
                                    color: root.textNormal
                                    font.family: C.Theme.fontFamily
                                    font.pixelSize: 10
                                    font.weight: Font.Medium
                                }
                                Rectangle {
                                    x: passName.x + Math.min(passName.implicitWidth + 7, passName.width)
                                    y: 4
                                    width: asyncText.implicitWidth + 10
                                    height: 17
                                    radius: 8
                                    visible: passRow.modelData.async === true
                                    color: "#1d2a1c"
                                    border.color: "#35482f"
                                    Text {
                                        id: asyncText
                                        anchors.centerIn: parent
                                        text: "ASYNC"
                                        color: root.green
                                        font.family: C.Theme.fontFamily
                                        font.pixelSize: 7
                                        font.weight: Font.Bold
                                    }
                                }
                                Text {
                                    id: passName
                                    // Item auxiliar invisivel para medir a posicao do chip async.
                                    x: passRow.expandable ? 28 : 11
                                    width: parent.width - x - 116
                                    text: passRow.modelData.name
                                    visible: false
                                    font.family: C.Theme.fontFamily
                                    font.pixelSize: 10
                                }
                                Text {
                                    anchors.right: parent.right
                                    anchors.rightMargin: 47
                                    y: 5
                                    text: passRow.modelData.text
                                    color: root.textPrimary
                                    font.family: C.Theme.fontNum
                                    font.pixelSize: 10
                                    font.weight: Font.DemiBold
                                }
                                Text {
                                    anchors.right: parent.right
                                    y: 5
                                    text: passRow.modelData.percentText
                                    color: root.textMuted
                                    font.family: C.Theme.fontNum
                                    font.pixelSize: 9
                                }
                                MicroBar {
                                    x: 11; y: 26
                                    width: parent.width - 11
                                    height: 3
                                    value: passRow.modelData.frac
                                    fillColor: passRow.accent
                                }

                                TapHandler {
                                    enabled: passRow.expandable
                                    acceptedButtons: Qt.LeftButton
                                    cursorShape: Qt.PointingHandCursor
                                    gesturePolicy: TapHandler.ReleaseWithinBounds
                                    onPressedChanged: root.passInteractionActive = pressed
                                    onCanceled: root.passInteractionActive = false
                                    onTapped: {
                                        var nextExpanded = !passRow.expanded
                                        // Atualiza o delegate na hora e persiste por nome para
                                        // sobreviver ao refresh do QVariantList a cada frame.
                                        passRow.expanded = nextExpanded
                                        root.setPassExpanded(passRow.modelData.name, nextExpanded)
                                    }
                                }

                                Column {
                                    id: childRows
                                    x: 27; y: 35
                                    width: parent.width - x
                                    visible: passRow.expanded
                                    spacing: 1

                                    Repeater {
                                        model: passRow.modelData.children
                                        delegate: Item {
                                            id: childRow
                                            required property var modelData
                                            readonly property bool active: childRow.modelData.active !== false
                                            width: childRows.width
                                            height: 22

                                            Rectangle {
                                                x: 0; y: 0
                                                width: 1; height: parent.height
                                                color: childRow.active
                                                       ? Qt.rgba(passRow.accent.r,
                                                                 passRow.accent.g,
                                                                 passRow.accent.b, 0.35)
                                                       : "#34362f"
                                            }
                                            Rectangle {
                                                x: 0; y: 10
                                                width: 8; height: 1
                                                color: childRow.active
                                                       ? Qt.rgba(passRow.accent.r,
                                                                 passRow.accent.g,
                                                                 passRow.accent.b, 0.35)
                                                       : "#34362f"
                                            }
                                            Text {
                                                x: 14; y: 3
                                                width: parent.width - 117
                                                text: childRow.modelData.name
                                                elide: Text.ElideRight
                                                color: childRow.active ? root.textSecondary : "#686a61"
                                                font.family: C.Theme.fontFamily
                                                font.pixelSize: 9
                                                font.italic: !childRow.active
                                            }
                                            Text {
                                                anchors.right: parent.right
                                                anchors.rightMargin: 47
                                                y: 3
                                                text: childRow.modelData.text
                                                color: childRow.active ? root.textNormal : root.textMuted
                                                font.family: C.Theme.fontNum
                                                font.pixelSize: 9
                                            }
                                            Text {
                                                anchors.right: parent.right
                                                y: 3
                                                text: childRow.modelData.shareText
                                                color: childRow.active ? root.textMuted : "#73776b"
                                                font.family: C.Theme.fontNum
                                                font.pixelSize: 8
                                            }
                                        }
                                    }
                                }
                            }
                        }

                        Text {
                            visible: root.gpuTimingSnapshot.length === 0
                            height: visible ? 42 : 0
                            text: "Coletando timestamps da GPU…"
                            color: root.textMuted
                            font.family: C.Theme.fontFamily
                            font.pixelSize: 10
                        }
                    }
                }

                Column {
                    id: sideColumn
                    width: parent.width - x
                    spacing: 10

                    Card {
                        width: parent.width
                        height: Math.max(220, categoryRows.implicitHeight + 69)

                        Text {
                            x: 16; y: 15
                            text: "MEMÓRIA POR CATEGORIA"
                            color: root.textPrimary
                            font.family: C.Theme.fontFamily
                            font.pixelSize: 11
                            font.weight: Font.DemiBold
                        }
                        Text {
                            anchors.right: parent.right
                            anchors.rightMargin: 16
                            y: 17
                            text: "% DO USO"
                            color: root.textMuted
                            font.family: C.Theme.fontFamily
                            font.pixelSize: 8
                        }

                        Column {
                            id: categoryRows
                            x: 16; y: 48
                            width: parent.width - 32
                            spacing: 8

                            Repeater {
                                model: root.statsModel.vramBreakdown
                                delegate: Item {
                                    id: vramRow
                                    required property var modelData
                                    readonly property bool expandable: vramRow.modelData.hasChildren === true
                                    property bool expanded: expandable
                                                            && root.vramExpanded(vramRow.modelData.name)
                                    readonly property bool untracked: vramRow.modelData.name === "Não rastreado"
                                    readonly property color accent: untracked ? "#4b4b43" : root.blue
                                    width: categoryRows.width
                                    height: 29 + (expanded ? vramChildRows.implicitHeight + 6 : 0)

                                    Behavior on height { NumberAnimation { duration: 130; easing.type: Easing.OutCubic } }

                                    Text {
                                        x: 0; y: 0
                                        width: 12
                                        visible: vramRow.expandable
                                        text: vramRow.expanded ? "−" : "+"
                                        color: root.textMuted
                                        font.family: C.Theme.fontNum
                                        font.pixelSize: 10
                                    }
                                    Text {
                                        x: vramRow.expandable ? 14 : 0
                                        y: 0
                                        width: parent.width - x - 85
                                        text: vramRow.modelData.name
                                        elide: Text.ElideRight
                                        color: vramRow.untracked ? root.textMuted : root.textNormal
                                        font.family: C.Theme.fontFamily
                                        font.pixelSize: 9
                                    }
                                    Text {
                                        anchors.right: parent.right
                                        y: 0
                                        text: vramRow.modelData.text
                                        color: root.textNormal
                                        font.family: C.Theme.fontNum
                                        font.pixelSize: 9
                                    }
                                    MicroBar {
                                        anchors.left: parent.left
                                        anchors.right: parent.right
                                        y: 20
                                        height: 3
                                        value: vramRow.modelData.frac
                                        fillColor: vramRow.accent
                                    }

                                    TapHandler {
                                        enabled: vramRow.expandable
                                        acceptedButtons: Qt.LeftButton
                                        cursorShape: Qt.PointingHandCursor
                                        gesturePolicy: TapHandler.ReleaseWithinBounds
                                        onTapped: {
                                            var nextExpanded = !vramRow.expanded
                                            vramRow.expanded = nextExpanded
                                            root.setVramExpanded(vramRow.modelData.name, nextExpanded)
                                        }
                                    }

                                    Column {
                                        id: vramChildRows
                                        x: 13; y: 27
                                        width: parent.width - x
                                        visible: vramRow.expanded
                                        spacing: 1

                                        Repeater {
                                            model: vramRow.modelData.children
                                            delegate: Item {
                                                id: vramChild
                                                required property var modelData
                                                readonly property bool active: vramChild.modelData.active !== false
                                                width: vramChildRows.width
                                                height: 20

                                                Rectangle {
                                                    x: 0; y: 0
                                                    width: 1; height: parent.height
                                                    color: vramChild.active
                                                           ? Qt.rgba(vramRow.accent.r, vramRow.accent.g,
                                                                     vramRow.accent.b, 0.35)
                                                           : "#34362f"
                                                }
                                                Rectangle {
                                                    x: 0; y: 9
                                                    width: 8; height: 1
                                                    color: vramChild.active
                                                           ? Qt.rgba(vramRow.accent.r, vramRow.accent.g,
                                                                     vramRow.accent.b, 0.35)
                                                           : "#34362f"
                                                }
                                                Text {
                                                    x: 14; y: 3
                                                    width: parent.width - 104
                                                    text: vramChild.modelData.name
                                                    elide: Text.ElideRight
                                                    color: vramChild.active ? root.textSecondary : "#686a61"
                                                    font.family: C.Theme.fontFamily
                                                    font.pixelSize: 9
                                                    font.italic: !vramChild.active
                                                }
                                                Text {
                                                    anchors.right: parent.right
                                                    anchors.rightMargin: 38
                                                    y: 3
                                                    text: vramChild.modelData.text
                                                    color: vramChild.active ? root.textNormal : root.textMuted
                                                    font.family: C.Theme.fontNum
                                                    font.pixelSize: 9
                                                }
                                                Text {
                                                    anchors.right: parent.right
                                                    y: 3
                                                    text: vramChild.modelData.shareText
                                                    color: vramChild.active ? root.textMuted : "#73776b"
                                                    font.family: C.Theme.fontNum
                                                    font.pixelSize: 8
                                                }
                                            }
                                        }
                                    }
                                }
                            }

                            Text {
                                visible: root.statsModel.vramBreakdown.length === 0
                                height: visible ? 28 : 0
                                text: "Sem dados — carregue uma cena."
                                color: root.textMuted
                                font.family: C.Theme.fontFamily
                                font.pixelSize: 9
                            }
                        }
                    }

                    Card {
                        width: parent.width
                        height: 200

                        Text {
                            x: 16; y: 15
                            text: "CONTEXTO DO FRAME"
                            color: root.textPrimary
                            font.family: C.Theme.fontFamily
                            font.pixelSize: 11
                            font.weight: Font.DemiBold
                        }

                        Column {
                            x: 16; y: 46
                            width: parent.width - 32
                            spacing: 0

                            Repeater {
                                model: [
                                    { label: "Render interno", value: root.statsModel.internalResolution },
                                    { label: "Saída", value: root.statsModel.outputResolution },
                                    // "visível / total" sempre foram RENDERÁVEIS da cena, nunca
                                    // draws — o rótulo antigo dizia "Draws visíveis" e mentia.
                                    // Draws de verdade ficam na seção "CPU / submissão".
                                    { label: "Lista visível CPU", value: root.statsModel.visibleDrawCount + " / " + root.statsModel.totalDrawCount },
                                    { label: "Oclusão CPU (legado)", value: root.statsModel.occludedDrawCount },
                                    { label: "Draws de cena", value: root.statsModel.sceneMeshDraws },
                                    { label: "Binds de material", value: root.statsModel.materialBinds },
                                    { label: "Draws com material fora do bindless", value: root.statsModel.materialFallbackDraws },
                                    { label: "SRV heap", value: root.statsModel.srvHeapText },
                                    { label: "Slots de cena", value: root.statsModel.gpuSlotsText },
                                    { label: "Tabelas da cena", value: root.statsModel.materialTableText },
                                    { label: "Rebake de micro-map", value: root.statsModel.ommRebakeText },
                                    { label: "ObjectConstants/frame", value: root.statsModel.objectConstantsText },
                                    { label: "RAM compartilhada", value: root.statsModel.vramNonLocalText }
                                 ]
                                 delegate: Item {
                                     id: summaryRow
                                     required property var modelData
                                    width: parent.width
                                    height: 27
                                    Text {
                                        anchors.left: parent.left
                                        anchors.verticalCenter: parent.verticalCenter
                                         text: summaryRow.modelData.label
                                        color: root.textMuted
                                        font.family: C.Theme.fontFamily
                                        font.pixelSize: 9
                                    }
                                    Text {
                                        anchors.right: parent.right
                                        anchors.verticalCenter: parent.verticalCenter
                                         text: summaryRow.modelData.value
                                        color: root.textNormal
                                        font.family: C.Theme.fontNum
                                        font.pixelSize: 9
                                    }
                                    Rectangle {
                                        anchors.left: parent.left
                                        anchors.right: parent.right
                                        anchors.bottom: parent.bottom
                                        height: 1
                                        color: root.divider
                                    }
                                }
                            }
                        }
                    }

                    // CPU: onde o tempo de preparação e submissão é gasto, e quantos draws cada
                    // passe emite. É a baseline da Fase 0 do GPU-DRIVEN-PLAN — o renderer
                    // GPU-driven ataca "Submissão" e os draws por passe, e sem estes números
                    // "ficou mais rápido" não seria verificável.
                    //
                    // "considerados" é o que o laço do passe visitou; "draws" é o que virou
                    // DrawIndexedInstanced. A diferença entre os dois É o filtro do passe.
                    Card {
                        width: parent.width
                        height: 64 + root.statsModel.rasterFallback.length * 22
                        visible: root.statsModel.rasterFallback.length > 0
                        Text {
                            x: 16; y: 14
                            text: "FALLBACK · ITENS ANTES DO CULLING"
                            color: root.textPrimary; font.pixelSize: 11; font.weight: Font.DemiBold
                        }
                        Column {
                            x: 16; y: 38; width: parent.width - 32
                            Repeater {
                                model: root.statsModel.rasterFallback
                                delegate: Item {
                                    required property var modelData
                                    width: parent.width; height: 22
                                    Text { text: parent.modelData.label; color: root.textMuted; font.pixelSize: 10 }
                                    Text { anchors.right: parent.right; text: parent.modelData.value; color: root.textNormal; font.pixelSize: 10 }
                                }
                            }
                        }
                    }
                    Card {
                        width: parent.width
                        height: 88 + (root.statsModel.cpuTimings.length + root.statsModel.submitPasses.length) * 22
                        visible: root.statsModel.submitPasses.length > 0

                        Text {
                            x: 16; y: 15
                            text: "CPU / SUBMISSÃO"
                            color: root.textPrimary
                            font.family: C.Theme.fontFamily
                            font.pixelSize: 11
                            font.weight: Font.DemiBold
                        }

                        Column {
                            x: 16; y: 40
                            width: parent.width - 32
                            spacing: 0

                            Repeater {
                                model: root.statsModel.cpuTimings
                                delegate: Item {
                                    id: cpuRow
                                    required property var modelData
                                    width: parent.width
                                    height: 22
                                    Text {
                                        anchors.left: parent.left
                                        anchors.verticalCenter: parent.verticalCenter
                                        text: cpuRow.modelData.label
                                        color: root.textMuted
                                        font.family: C.Theme.fontFamily
                                        font.pixelSize: 9
                                    }
                                    Text {
                                        anchors.right: parent.right
                                        anchors.verticalCenter: parent.verticalCenter
                                        text: cpuRow.modelData.ms.toFixed(3) + " ms"
                                        color: root.textNormal
                                        font.family: C.Theme.fontNum
                                        font.pixelSize: 9
                                    }
                                }
                            }

                            Rectangle {
                                width: parent.width
                                height: 1
                                color: root.divider
                            }

                            Repeater {
                                model: root.statsModel.submitPasses
                                delegate: Item {
                                    id: submitPassRow
                                    required property var modelData
                                    width: parent.width
                                    height: 22
                                    Text {
                                        anchors.left: parent.left
                                        anchors.verticalCenter: parent.verticalCenter
                                        text: submitPassRow.modelData.label
                                        color: root.textMuted
                                        font.family: C.Theme.fontFamily
                                        font.pixelSize: 9
                                    }
                                    Text {
                                        anchors.right: parent.right
                                        anchors.verticalCenter: parent.verticalCenter
                                        // "mat" e o bind por item; com o caminho bindless
                                        // ligado ele zera e a coluna passa a mostrar quantos
                                        // draws leram a tabela e quantas linhas foram
                                        // escritas. Sem os dois, o A/B so apareceria como
                                        // um numero sumindo.
                                        text: submitPassRow.modelData.draws + " draws  ·  " +
                                              submitPassRow.modelData.considered + " vistos  ·  " +
                                              (submitPassRow.modelData.bindless > 0
                                                  ? submitPassRow.modelData.bindless + " bindless  ·  " +
                                                    submitPassRow.modelData.matRows + " linhas"
                                                  : submitPassRow.modelData.matBinds + " mat")
                                        color: root.textNormal
                                        font.family: C.Theme.fontNum
                                        font.pixelSize: 9
                                    }
                                }
                            }
                        }
                    }

                    // Sombra do sol: quanto cada cascata desenha e com que frequência ela
                    // dispara. A taxa (X/64) é o que o cache de cascata muda; a média por
                    // frame é o produto das duas colunas e é o número a comparar num A/B.
                    Card {
                        width: parent.width
                        height: 270
                        visible: root.statsModel.shadowCascades.length > 0

                        Text {
                            x: 16; y: 15
                            text: "SOMBRA DO SOL (CSM)"
                            color: root.textPrimary
                            font.family: C.Theme.fontFamily
                            font.pixelSize: 11
                            font.weight: Font.DemiBold
                        }
                        Text {
                            anchors.right: parent.right
                            anchors.rightMargin: 16
                            y: 17
                            text: "ESTÁT · DIN     RE-RASTERIZA"
                            color: root.textMuted
                            font.family: C.Theme.fontFamily
                            font.pixelSize: 8
                        }

                        Column {
                            x: 16; y: 46
                            width: parent.width - 32
                            spacing: 0

                            Repeater {
                                model: root.statsModel.shadowCascades
                                // Duas linhas por cascata: a de cima é a medida (quanto desenha,
                                // com que frequência), a de baixo é o diagnóstico (o que cada
                                // filtro cortou e quanto o fit andou). Numa linha só o
                                // diagnóstico passava por baixo do valor — o card é estreito e
                                // texto monoespaçado de 3 campos não cabe ao lado do número.
                                delegate: Item {
                                    id: csmRow
                                    required property var modelData
                                    readonly property bool summary: csmRow.modelData.summary === true
                                    width: parent.width
                                    height: csmRow.summary ? 30 : 38

                                    Text {
                                        id: csmName
                                        anchors.left: parent.left
                                        y: csmRow.summary ? (csmRow.height - height) / 2 : 5
                                        text: csmRow.modelData.name
                                        color: csmRow.summary ? root.textNormal : root.textMuted
                                        font.family: C.Theme.fontFamily
                                        font.pixelSize: 9
                                        font.weight: csmRow.summary ? Font.DemiBold : Font.Normal
                                    }
                                    Text {
                                        id: csmRate
                                        anchors.right: parent.right
                                        anchors.verticalCenter: csmName.verticalCenter
                                        text: csmRow.modelData.shareText
                                        color: root.textMuted
                                        font.family: C.Theme.fontNum
                                        font.pixelSize: 9
                                        horizontalAlignment: Text.AlignRight
                                        width: 52
                                    }
                                    Text {
                                        anchors.right: csmRate.left
                                        anchors.rightMargin: 10
                                        anchors.verticalCenter: csmName.verticalCenter
                                        text: csmRow.modelData.text
                                        color: root.textNormal
                                        font.family: C.Theme.fontNum
                                        font.pixelSize: 9
                                    }
                                    // Diagnóstico: cortes de cada filtro e deslocamento do fit.
                                    Text {
                                        anchors.left: parent.left
                                        anchors.right: parent.right
                                        anchors.top: csmName.bottom
                                        anchors.topMargin: 2
                                        text: csmRow.modelData.cullText
                                        color: root.textMuted
                                        opacity: 0.6
                                        font.family: C.Theme.fontNum
                                        font.pixelSize: 8
                                        elide: Text.ElideRight
                                        visible: !csmRow.summary
                                    }
                                    Rectangle {
                                        anchors.left: parent.left
                                        anchors.right: parent.right
                                        anchors.bottom: parent.bottom
                                        height: 1
                                        color: root.divider
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }
}
