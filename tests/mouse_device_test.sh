#!/usr/bin/env bash
set -euo pipefail

torch=$1
root=$(mktemp -d "${TMPDIR:-/tmp}/torch-mouse-device.XXXXXX")
xvfb_pid=
cleanup() {
    [[ -n "$xvfb_pid" ]] && kill "$xvfb_pid" 2>/dev/null || true
    rm -rf "$root"
}
trap cleanup EXIT

mkdir -p "$root/base/scripts"
cat >"$root/base/scripts/driver.cs" <<'TORQUE'
// Retail's initial camera is first person before controls or prefs load.
// The stock toggle must still be able to move between the two modes.
echo("CAMERA INITIAL" SPC $firstPerson);
$firstPerson = !$firstPerson;
echo("CAMERA TOGGLED" SPC $firstPerson);
$firstPerson = !$firstPerson;
echo("CAMERA RESTORED" SPC $firstPerson);
echo("MOUSE DISABLE" SPC disableMouse());
echo("MOUSE ENABLE" SPC enableMouse());

// The retail controlDefaults.cs vehicle callback copies these three
// fields through the ActionMap API after the server assigns a pilot seat.
function ActionMap::copyBind(%this, %source, %command)
{
    %bind = %source.getBinding(%command);
    if (%bind $= "")
        return;
    %device = getField(%bind, 0);
    %event = getField(%bind, 1);
    %style = %source.isInverted(%device, %event) ? "SDI" : "SD";
    %this.bind(%device, %event, %style, %source.getDeadZone(%device, %event),
        %source.getScale(%device, %event), %command);
}
new ActionMap(pilotSource);
new ActionMap(passengerKeys);
pilotSource.bind(keyboard, e, moveforward);
pilotSource.bind(mouse, button0, mouseFire);
pilotSource.bind(mouse0, button1, mouseJet);
pilotSource.bind(mouse, xaxis, yaw);
pilotSource.bind(mouse, yaxis, "S", 1.5, pitch);
pilotSource.bind(mouse, zaxis, cycleWeaponAxis);
pilotSource.bind(joystick0, xaxis, joystickMoveX);
passengerKeys.copyBind(pilotSource, moveforward);
passengerKeys.copyBind(pilotSource, mouseFire);
passengerKeys.copyBind(pilotSource, mouseJet);
passengerKeys.copyBind(pilotSource, yaw);
passengerKeys.copyBind(pilotSource, pitch);
passengerKeys.copyBind(pilotSource, cycleWeaponAxis);
passengerKeys.copyBind(pilotSource, joystickMoveX);
echo("PILOT FORWARD" SPC passengerKeys.getCommand(keyboard,e));
echo("PILOT FIRE" SPC passengerKeys.getCommand(mouse0,button0));
echo("PILOT JET" SPC passengerKeys.getCommand(mouse,button1));
echo("PILOT YAW" SPC passengerKeys.getCommand(mouse,xaxis));
echo("PILOT WHEEL" SPC passengerKeys.getCommand(mouse0,zaxis));
echo("PILOT JOYSTICK" SPC passengerKeys.getCommand(joystick,xaxis));
echo("PILOT PITCH SOURCE" SPC pilotSource.getBinding(pitch));

// The retail pilot inversion preference rebinds this same mouse event.
%pitch = pilotSource.getBinding(pitch);
%device = getField(%pitch, 0);
%event = getField(%pitch, 1);
passengerKeys.bind(%device, %event, "SDI", pilotSource.getDeadZone(%device,%event),
    pilotSource.getScale(%device,%event), pitch);
echo("PILOT PITCH INVERTED" SPC passengerKeys.isInverted(mouse0,yaxis));
echo("PILOT PITCH SCALE" SPC passengerKeys.getScale(mouse0,yaxis));
passengerKeys.unbind(mouse0, button1);
echo("PILOT JET REMOVED" SPC (passengerKeys.getCommand(mouse,button1) $= ""));
quit();
TORQUE
Xvfb -displayfd 3 -screen 0 1024x768x24 -ac -nolisten tcp \
    3>"$root/display" >"$root/xvfb.log" 2>&1 &
xvfb_pid=$!
for _ in $(seq 1 50); do
    [[ -s "$root/display" ]] && break
    sleep 0.1
done
read -r display <"$root/display"

timeout --kill-after=3s 25s env \
    DISPLAY=":$display" TORCH_TMPDIR="$root" SDL_VIDEODRIVER=x11 SDL_AUDIODRIVER=dummy \
    ALSOFT_DRIVERS=null LIBGL_ALWAYS_SOFTWARE=1 LP_NUM_THREADS=2 \
    "$torch" -data "$root" -mod base -output "$root/out" -demo-mode \
    -nologin -won off -exec scripts/driver.cs -quit-after-frames 2 >"$root/client.log" 2>&1 || {
    cat "$root/client.log" >&2
    exit 1
}

for expected in 'INITIAL 1' 'TOGGLED 0' 'RESTORED 1'; do
    if ! grep -qFx "[INFO] CAMERA $expected" "$root/client.log"; then
        grep -F '[INFO] CAMERA' "$root/client.log" || true
        echo "Expected camera $expected" >&2
        exit 1
    fi
done
grep -qF '[INFO] MOUSE DISABLE 1' "$root/client.log"
grep -qF '[INFO] MOUSE ENABLE 1' "$root/client.log"
grep -qF '[INFO] PILOT FORWARD moveforward' "$root/client.log"
grep -qF '[INFO] PILOT FIRE mouseFire' "$root/client.log"
grep -qF '[INFO] PILOT JET mouseJet' "$root/client.log"
grep -qF '[INFO] PILOT YAW yaw' "$root/client.log"
grep -qF '[INFO] PILOT WHEEL cycleWeaponAxis' "$root/client.log"
grep -qF '[INFO] PILOT JOYSTICK joystickMoveX' "$root/client.log"
grep -qF $'[INFO] PILOT PITCH SOURCE mouse0\tyaxis' "$root/client.log"
grep -qF '[INFO] PILOT PITCH INVERTED 1' "$root/client.log"
grep -qF '[INFO] PILOT PITCH SCALE 1.5' "$root/client.log"
grep -qF '[INFO] PILOT JET REMOVED 1' "$root/client.log"
! grep -qF 'is not in this action map' "$root/client.log"
printf 'mouse device and vehicle ActionMap controls passed\n'
