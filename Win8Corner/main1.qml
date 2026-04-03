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
    
    Rectangle {
        id: indicator
        
        width: 40
        height: 40
        radius: 20
        color: "red"
        opacity: 0
        scale: 0.1                 // Animate scale, not the window size
        
        x: -width/2
        y: -height/2
        
        Behavior on opacity {
            NumberAnimation { duration: 120; easing.type: Easing.OutCubic }
        }
        Behavior on scale {
            NumberAnimation { duration: 150; easing.type: Easing.OutCubic }
        }
    }
    
    // Window still snaps instantly — no Behavior on width/height
    MouseArea {
        anchors.fill: parent
        hoverEnabled: true
        cursorShape: Qt.PointingHandCursor
        
        onEntered: {
            triggered = false
            root.width = 40
            root.height = 40
            indicator.opacity = 1
            indicator.scale = 1.0
        }
        
        onClicked: {
            if (!triggered && cornerCommand !== "") {
                triggered = true
                hotCornerLauncher.launch(cornerCommand)
            }
        }
        
        onExited: {
            triggered = false
            root.width = 4
            root.height = 4
            indicator.opacity = 0
            indicator.scale = 0.1
        }
    }
}
