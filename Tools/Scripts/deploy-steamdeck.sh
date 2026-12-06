#!/usr/bin/env bash
set -euo pipefail

script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=steamdeck-build-paths.sh
source "$script_dir/steamdeck-build-paths.sh"

repo_root="$(cd "$script_dir/../.." && pwd)"

default_deploy_source="$(ge_steamdeck_default_host_dist_dir)/steamdeck-player"
source_dir="${GE_STEAMDECK_DEPLOY_SOURCE:-$default_deploy_source}"
host="${GE_STEAMDECK_HOST:-}"
user="${GE_STEAMDECK_SSH_USER:-deck}"
ssh_key="${GE_STEAMDECK_SSH_KEY:-}"
remote_dir="${GE_STEAMDECK_REMOTE_DIR:-/home/deck/devkit-game/GameEnginePlayer_Linux}"
app_name="${GE_STEAMDECK_APP_NAME:-Open Engine Player}"
register_shortcut=1
launch_after=0

usage() {
  cat <<EOF
Usage: $0 --host HOST [options]

Deploy an already-built GameEngine Steam Deck package over SSH.

Options:
  --source DIR          Local package folder (default: GameEngine/Build/SteamDeck/steamdeck-player)
  --host HOST           Steam Deck hostname or IP address
  --user USER           SSH user (default: deck)
  --ssh-key PATH        SSH private key. If omitted, the script tries common keys.
  --remote-dir DIR      Install folder on Deck (default: /home/deck/devkit-game/GameEnginePlayer_Linux)
  --app-name NAME       Steam shortcut name (default: Open Engine Player)
  --no-shortcut         Skip Steam shortcut registration
  --launch              Launch after deploy when devkit utilities are present
  -h, --help            Show this help

Environment mirrors the options:
  GE_STEAMDECK_DEPLOY_SOURCE, GE_STEAMDECK_HOST, GE_STEAMDECK_SSH_USER,
  GE_STEAMDECK_SSH_KEY, GE_STEAMDECK_REMOTE_DIR, GE_STEAMDECK_APP_NAME
EOF
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --source)
      source_dir="${2:-}"
      shift 2
      ;;
    --host)
      host="${2:-}"
      shift 2
      ;;
    --user)
      user="${2:-}"
      shift 2
      ;;
    --ssh-key)
      ssh_key="${2:-}"
      shift 2
      ;;
    --remote-dir)
      remote_dir="${2:-}"
      shift 2
      ;;
    --app-name)
      app_name="${2:-}"
      shift 2
      ;;
    --no-shortcut)
      register_shortcut=0
      shift
      ;;
    --launch)
      launch_after=1
      shift
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    *)
      echo "ERROR: Unknown argument: $1" >&2
      usage >&2
      exit 2
      ;;
  esac
done

if [[ -z "$host" ]]; then
  echo "ERROR: Steam Deck host is required. Set it in Build Settings or pass --host deck@ip/hostname." >&2
  exit 2
fi

if [[ "$host" == *@* ]]; then
  user="${host%@*}"
  host="${host#*@}"
fi

# A host can be a name, an IPv4 address or an IPv6 address, with or without brackets and a zone
# ('%en0'). ssh takes an IPv6 address only without brackets.
if [[ "$host" == \[*\] ]]; then
  host="${host#\[}"
  host="${host%\]}"
fi

# ssh reads a user or host that starts with '-' as an option, and rsync's remote shell parses
# the install folder: refuse these words before anything connects.
user_pattern='^[A-Za-z0-9._][A-Za-z0-9._-]*$'
host_pattern='^[A-Za-z0-9._:%][A-Za-z0-9._:%-]*$'
remote_dir_pattern='^(~/)?[A-Za-z0-9._/+][A-Za-z0-9._/+-]*$'
if [[ ! "$user" =~ $user_pattern ]]; then
  echo "ERROR: Steam Deck SSH user must hold only letters, digits, '.', '_' and '-', and must not start with '-': $user" >&2
  exit 2
fi
if [[ ! "$host" =~ $host_pattern ]]; then
  echo "ERROR: Steam Deck host must be a host name or an IP address, and must not start with '-': $host" >&2
  exit 2
fi
if [[ "$remote_dir" == *[[:space:]]* ]]; then
  echo "ERROR: Steam Deck install folder must not hold a space: rsync gives the folder to the Deck's shell, which splits it at the space: $remote_dir" >&2
  exit 2
fi
if [[ ! "$remote_dir" =~ $remote_dir_pattern ]]; then
  echo "ERROR: Steam Deck install folder must hold only letters, digits, '.', '_', '/', '+' and '-' (a leading '~/' is the Deck user's home): $remote_dir" >&2
  exit 2
fi

if [[ -z "$source_dir" || ! -d "$source_dir" ]]; then
  echo "ERROR: Deploy source folder not found: $source_dir" >&2
  exit 1
fi

if [[ ! -f "$source_dir/launch.sh" && ! -f "$source_dir/Player" ]]; then
  echo "ERROR: Deploy source does not look like a Steam Deck Player package: $source_dir" >&2
  exit 1
fi

expand_home() {
  local value="$1"
  if [[ "$value" == "~/"* ]]; then
    printf '%s/%s' "$HOME" "${value#~/}"
  else
    printf '%s' "$value"
  fi
}

if [[ -z "$ssh_key" ]]; then
  candidates=(
    "$HOME/.ssh/gameengine_steamdeck"
    "$HOME/.config/steamos-devkit/devkit_rsa"
    "$HOME/.local/share/steamos-devkit/steamos-devkit/devkit_rsa"
    "$HOME/Library/Application Support/SteamOS Devkit/devkit_rsa"
  )
  for candidate in "${candidates[@]}"; do
    if [[ -f "$candidate" ]]; then
      ssh_key="$candidate"
      break
    fi
  done
else
  ssh_key="$(expand_home "$ssh_key")"
fi

ssh_args=(-o BatchMode=yes -o ConnectTimeout=10)
if [[ -n "$ssh_key" ]]; then
  if [[ ! -f "$ssh_key" ]]; then
    echo "ERROR: SSH key path does not exist: $ssh_key" >&2
    exit 1
  fi
  ssh_args+=(-i "$ssh_key")
fi

ssh_target="$user@$host"
# rsync splits its -e command by rules of its own, with no backslash escape, and reads a host only
# up to its first ':', so no IPv6 form reaches it whole. rsync gets a placeholder host instead, and
# starts ssh through a wrapper that holds the ssh options and the real target as a bash array.
rsync_host=ge-steam-deck
ssh_wrapper_dir="$(mktemp -d /tmp/ge-deck-deploy.XXXXXX)"
trap 'rm -rf "$ssh_wrapper_dir"' EXIT
printf '#!/usr/bin/env bash\nif [[ "$1" != %s ]]; then echo "ssh-for-rsync: rsync asked for host $1" >&2; exit 2; fi\nshift\nexec ssh %s"$@"\n' \
  "$rsync_host" "$(printf '%q ' "${ssh_args[@]}" "$ssh_target")" > "$ssh_wrapper_dir/ssh-for-rsync"
chmod +x "$ssh_wrapper_dir/ssh-for-rsync"

echo "== GameEngine Steam Deck deploy =="
echo "Source:    $source_dir"
echo "Target:    $ssh_target:$remote_dir"
if [[ -n "$ssh_key" ]]; then
  echo "SSH key:   $ssh_key"
else
  echo "SSH key:   default ssh-agent / ~/.ssh config"
fi

if ! command -v rsync >/dev/null 2>&1; then
  echo "ERROR: rsync is required for deployment." >&2
  exit 1
fi

# Quotes one word for the Deck user's shell: the word goes between single quotes, and each
# single quote in it is written as '\''.
remote_quote() {
  local rest="$1" quote="'" quoted=""
  while [[ "$rest" == *$quote* ]]; do
    quoted+=${rest%%$quote*}$quote\\$quote$quote
    rest=${rest#*$quote}
  done
  printf "'%s'" "$quoted$rest"
}

# Every remote command starts with these assignments and reads the words only as "$remote_dir"
# and "$app_name", so no word is parsed as shell text on the Deck.
remote_dir_word="$(remote_quote "$remote_dir")"
if [[ "$remote_dir" == "~/"* ]]; then
  remote_dir_word="~/$(remote_quote "${remote_dir#\~/}")"
fi
remote_words="remote_dir=$remote_dir_word
app_name=$(remote_quote "$app_name")
"

ssh "${ssh_args[@]}" "$ssh_target" "$remote_words"'mkdir -p "$remote_dir"'
rsync -az --delete --chmod=Du=rwx,Dgo=rx,Fu=rw,Fgo=r --exclude='.DS_Store' \
  -e "$ssh_wrapper_dir/ssh-for-rsync" \
  "$source_dir"/ "$rsync_host:$remote_dir"/

IFS= read -r -d '' make_launcher_cmd <<'REMOTE' || true
chmod +x "$remote_dir/Player" "$remote_dir/launch.sh" 2>/dev/null || true
launcher="$remote_dir/$app_name"
if [[ ! -x "$launcher" ]]; then
  printf '%s\n' '#!/usr/bin/env bash' 'exec "$(dirname "$0")/launch.sh" "$@"' > "$launcher" && chmod +x "$launcher"
fi
REMOTE
ssh "${ssh_args[@]}" "$ssh_target" "$remote_words$make_launcher_cmd"

# In the desktop entries below, Version= is the Desktop Entry Specification version the file
# follows, not the game's or the engine's version.
IFS= read -r -d '' install_desktop_cmd <<'REMOTE' || true
set -euo pipefail
# The Desktop Entry Specification writes a backslash, a newline, a tab and a carriage return in a
# string value as \\, \n, \t and \r, and a leading space as \s. A quoted Exec argument also puts a
# backslash before ", `, $ and \, and writes a literal % as %%.
desktop_string() {
  local i c
  escaped=""
  for (( i = 0; i < ${#1}; i++ )); do
    c="${1:i:1}"
    case "$c" in
      '\') escaped+='\\' ;;
      $'\n') escaped+='\n' ;;
      $'\t') escaped+='\t' ;;
      $'\r') escaped+='\r' ;;
      ' ') if (( i == 0 )); then escaped+='\s'; else escaped+=' '; fi ;;
      *) escaped+="$c" ;;
    esac
  done
}
desktop_exec_argument() {
  local i c
  escaped=""
  for (( i = 0; i < ${#1}; i++ )); do
    c="${1:i:1}"
    case "$c" in
      '"'|'`'|'$') escaped+='\\'"$c" ;;
      '\') escaped+='\\\\' ;;
      $'\n') escaped+='\n' ;;
      $'\t') escaped+='\t' ;;
      $'\r') escaped+='\r' ;;
      '%') escaped+='%%' ;;
      *) escaped+="$c" ;;
    esac
  done
}
# Fills the placeholders of one line from left to right in one pass, so that a value which holds
# a placeholder's text is written as given. On an Exec= line the program path is one argument.
fill_placeholders() {
  local rest="$1" out=""
  while [[ "$rest" == *__* ]]; do
    out+=${rest%%__*}
    rest=__${rest#*__}
    if [[ "$1" == Exec=* && "$rest" == "__INSTALL_DIR__/__APP_NAME__"* ]]; then
      out+=$exec_value; rest=${rest#"__INSTALL_DIR__/__APP_NAME__"}
    elif [[ "$rest" == "__INSTALL_DIR__"* ]]; then
      out+=$dir_value; rest=${rest#"__INSTALL_DIR__"}
    elif [[ "$rest" == "__APP_NAME__"* ]]; then
      out+=$name_value; rest=${rest#"__APP_NAME__"}
    else
      out+=_; rest=${rest#_}
    fi
  done
  filled="$out$rest"
}
desktop_string "$remote_dir"; dir_value="$escaped"
desktop_string "$app_name"; name_value="$escaped"
desktop_exec_argument "$remote_dir/$app_name"; exec_value="$escaped"
desktop_src="$remote_dir/gameengine-player.desktop"
desktop_dst="$HOME/.local/share/applications/gameengine-player.desktop"
mkdir -p "$HOME/.local/share/applications"
if [[ -f "$desktop_src" ]]; then
  while IFS= read -r line || [[ -n "$line" ]]; do
    fill_placeholders "$line"
    printf '%s\n' "$filled"
  done < "$desktop_src" > "$desktop_dst"
elif [[ -f "$remote_dir/icon.png" ]]; then
  printf '%s\n' '[Desktop Entry]' 'Type=Application' 'Version=1.0' "Name=$name_value" \
    'Comment=Open Engine Player' "Exec=\"$exec_value\"" "Path=$dir_value" "Icon=$dir_value/icon.png" \
    'Terminal=false' 'Categories=Game;' 'StartupWMClass=Player' > "$desktop_dst"
else
  echo 'No icon.png in package; skipping .desktop install.'
  exit 0
fi
chmod 644 "$desktop_dst"
if command -v update-desktop-database >/dev/null 2>&1; then
  update-desktop-database "$HOME/.local/share/applications" || true
fi
echo "Installed desktop entry: $desktop_dst"
REMOTE
ssh "${ssh_args[@]}" "$ssh_target" "$remote_words$install_desktop_cmd"

if [[ "$register_shortcut" -eq 1 ]]; then
  IFS= read -r -d '' shortcut_cmd <<'REMOTE' || true
launcher="$remote_dir/$app_name"
if command -v steam-client-create-shortcut >/dev/null 2>&1; then
  create_shortcut=steam-client-create-shortcut
elif [[ -x "$HOME/devkit-utils/steam-client-create-shortcut" ]]; then
  create_shortcut="$HOME/devkit-utils/steam-client-create-shortcut"
else
  echo "Steam shortcut tool not found. In Steam: remove the launch.sh entry, then Add Non-Steam Game and pick \"$app_name\" (not launch.sh)."
  exit 0
fi
"$create_shortcut" --name "$app_name" --directory "$remote_dir" --command "$launcher" --icon "$remote_dir/icon.png" 2>/dev/null ||
  "$create_shortcut" --name "$app_name" --directory "$remote_dir" --command "$launcher" ||
  echo 'Steam shortcut registration failed; continuing.'
REMOTE
  ssh "${ssh_args[@]}" "$ssh_target" "$remote_words$shortcut_cmd"
fi

if [[ "$launch_after" -eq 1 ]]; then
  IFS= read -r -d '' launch_cmd <<'REMOTE' || true
if command -v steam-client-launch >/dev/null 2>&1; then
  steam-client-launch "$app_name" || nohup "$remote_dir/launch.sh" >/tmp/gameengine-player.log 2>&1 &
elif [[ -x "$HOME/devkit-utils/steam-client-launch" ]]; then
  "$HOME/devkit-utils/steam-client-launch" "$app_name" || nohup "$remote_dir/launch.sh" >/tmp/gameengine-player.log 2>&1 &
else
  nohup "$remote_dir/launch.sh" >/tmp/gameengine-player.log 2>&1 &
fi
REMOTE
  ssh "${ssh_args[@]}" "$ssh_target" "$remote_words$launch_cmd"
fi

echo "Deploy complete."
