import QtQuick
import QtQuick.Window

Window {
    id: root
    width: 4
    height: 4
    visible: false
    color: "transparent"
    
    property string cornerCommand: ""
    property bool triggered: false
    property bool hovered: false
    
    Rectangle {
        id: startBtn
        width: 200
        height: 113
        opacity: hovered ? 1 : 0
        scale: hovered ? 1.0 : 0.1
        transformOrigin: Item.BottomLeft
        
        Behavior on opacity {
            NumberAnimation { duration: 120; easing.type: Easing.OutCubic }
        }
        Behavior on scale {
            NumberAnimation { duration: 150; easing.type: Easing.OutCubic }
        }
        
        Image {
            anchors.fill: parent
            source: "start.png"
            fillMode: Image.PreserveAspectCrop
        }
        
        Item {
            anchors.left: parent.left
            anchors.top: parent.top
            anchors.bottom: parent.bottom
            width: parent.width * (2/3)
            
            Column {
                anchors.centerIn: parent
                spacing: 4
                
                Text {
                    font.pixelSize: 30
                    text: "Start"
                    color: "white"
                }
                
                Text {
                    id: clockText
                    font.pixelSize: 20
                    font.bold: true
                    color: "white"
                    horizontalAlignment: Text.AlignHCenter
                }
                
                Text {
                    id: dateText
                    font.pixelSize: 14
                    color: "#dddddd"
                    horizontalAlignment: Text.AlignHCenter
                }
            }
            
            Timer {
                interval: 1000
                running: root.hovered
                repeat: true
                triggeredOnStart: true
                onTriggered: {
                    const d = new Date()
                    clockText.text = Qt.formatTime(d, "hh:mm AP")
                    dateText.text = Qt.formatDate(d, "ddd, dd MMM yyyy")
                }
            }
        }
    }
    
    MouseArea {
        anchors.fill: parent
        hoverEnabled: true
        
        onEntered: {
            triggered = false
            hovered = true
            root.width = 200
            root.height = 113
        }
        onClicked: {
            if (!triggered && cornerCommand !== "") {
                triggered = true
                hotCornerLauncher.launch(cornerCommand)
            }
        }
        onExited: {
            triggered = false
            hovered = false
            root.width = 4
            root.height = 4
        }
    }
    
    // Icons declared AFTER MouseArea — get events first
    Item {
        anchors.top: parent.top
        anchors.bottom: parent.bottom
        anchors.right: parent.right
        width: 40
        opacity: hovered ? 1 : 0
        scale: hovered ? 1.0 : 0.1
        transformOrigin: Item.BottomRight  // grows from bottom-right corner to match startBtn
        
        Behavior on opacity {
            NumberAnimation { duration: 120; easing.type: Easing.OutCubic }
        }
        Behavior on scale {
            NumberAnimation { duration: 150; easing.type: Easing.OutCubic }
        }
        
        Rectangle {
            anchors.fill: parent
            color: "black"
            opacity: 0.5
        }
        
        Column {
            anchors.centerIn: parent
            spacing: 10
            
            Item {
                width: 40
                height: 40
                Image {
                    anchors.fill: parent
                    source: "wifi.svg"
                    sourceSize.width: parent.width
                    sourceSize.height: parent.height
                }
                MouseArea {
                    anchors.fill: parent
                    cursorShape: Qt.PointingHandCursor
                    onClicked: hotCornerLauncher.launch("winnm")
                }
            }
            
            Item {
                width: 40
                height: 40
                Image {
                    anchors.fill: parent
                    source: "bluetooth.svg"
                    sourceSize.width: parent.width
                    sourceSize.height: parent.height
                }
                MouseArea {
                    anchors.fill: parent
                    cursorShape: Qt.PointingHandCursor
                    onClicked: hotCornerLauncher.launch("winbt")
                }
            }
        }
    }
}
