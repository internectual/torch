#!/usr/bin/env bash
set -eu

client=$1
server=$2

client_help=$($client --help)
server_help=$($server --help)

for option in "-demo <file.rec>" "--demo <file.rec>" "-playdemo <file.rec>" \
    "-demo-mode" "-demo-master-server <url>" "-mapper <map>" "-output <dir>" "-mod <path>" "-exec,-e <file>" \
    "demoMasterServer" "demoAllowConnect" "demoAllowWatch" "default: empty = LAN" \
    "isDemo()" "isDemoPlaying()" \
    "-quit-after-frames <n>" 'connect("host:port")' \
    "watchServer <host:port>" "loadMission <name>" \
    "-won <off|local|remote>" "-won-server <host:port>" "-won-verifier <file>" "-won-master-sources <list>" "-t2-build <n>" \
    "TORCH-RUN-START"; do
    case "$client_help" in
        *"$option"*) ;;
        *) printf 'client help missing: %s\n' "$option" >&2; exit 1 ;;
    esac
done

for option in "-mission <name> <type>" "-serverprefs <file>" "-data <dir>" "-output <dir>" "console.log"; do
    case "$server_help" in
        *"$option"*) ;;
        *) printf 'server help missing: %s\n' "$option" >&2; exit 1 ;;
    esac
done
