// Exercise the actual stock Warrior Setup -> GuiPlayerView path after the
// startup intro/EULA schedule has finished. Use a temporary test warrior so
// the preview is initialized without logging in or touching saved prefs.
loadGui("gamegui");
exec("scripts/gamegui.cs");
$pref::Player::Count = 1;
$pref::Player::Current = 0;
$pref::Player[0] = "Torch\tBioderm\thorde\tDerm2";
function openWarriorPreviewSmoke() {
   Canvas.popDialog(EULADlg);
   Canvas.setContent(GameGui);
   GM_WarriorPane.onActivate(GM_WarriorPane);
}
function captureWarriorPreviewSmoke() {
   screenshot("warrior-preview.png");
   quit();
}
schedule(3000, 0, "openWarriorPreviewSmoke");
schedule(4500, 0, "captureWarriorPreviewSmoke");
