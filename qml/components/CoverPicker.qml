import QtQuick
import QtQuick.Dialogs

// Seletor de imagem do sistema para a capa da playlist. Fica num arquivo à parte, carregado por URL só na hora
// de usar: assim o módulo QtQuick.Dialogs não ocupa memória de quem nunca troca uma capa.
FileDialog {
    title: qsTr("Escolher a capa da playlist")
    fileMode: FileDialog.OpenFile
    nameFilters: [qsTr("Imagens (%1)").arg("*.jpg *.jpeg *.png *.webp *.bmp *.gif")]
}
