#!/bin/zsh
# Starts a game in the CrossOver bottle with the DoomVK graphics fixes. Usage: play.zsh doom|detroit
# Installed by "Install Game Fixes.app" into ~/Library/Application Support/DoomVK Fixes, next to config.sh.
# The game's log (~/Library/Logs/<game>.log) gets "doomvk: NN fps" every 5 s and any fatal error.
HERE="${0:A:h}"
source "$HERE/config.sh"  # CX, BOTTLE, DOOM_EXE, DETROIT_EXE, DETROIT_DIR, SCREEN_W, SCREEN_H
GAME=$1

case $GAME in
  doom)  # skips the idTech launcher (it hangs under Wine); windowed, because fullscreen is a white window
    EXE=$DOOM_EXE; ARGS=(+com_skipIntroVideo 1 +r_fullscreen 0); LOG=~/Library/Logs/doom-eternal.log ;;
  detroit)
    EXE=$DETROIT_EXE; ARGS=(); LOG=~/Library/Logs/detroit.log
    cd "$DETROIT_DIR" || exit 1 ;;  # Detroit opens its data (BigFile_PC.*) relative to the current folder
  *) echo "usage: play.zsh doom|detroit"; exit 1 ;;
esac

detroit_fixes() {
  local g="$DETROIT_DIR/GraphicOptions.JSON" c="$DETROIT_DIR/ShaderCache"
  # Until its first-run setup is finished, the game resets itself to auto-detected settings
  # (30 fps cap, double resolution, Ultra). Put back the settings that hold a steady 60.
  if [[ -f $g ]] && grep -q '"FRAME_RATE_LIMIT": 0' "$g"; then
    sed -i '' -E \
      -e "s/(\"FULLSCREEN_RESOLUTION_WIDTH\": )[0-9]+/\1$SCREEN_W/" \
      -e "s/(\"FULLSCREEN_RESOLUTION_HEIGHT\": )[0-9]+/\1$SCREEN_H/" \
      -e 's/("RESOLUTION_SCALING": )[0-9.]+/\11.0/' \
      -e 's/("FRAME_RATE_LIMIT": )0/\11/' \
      -e 's/("(SHADOW_QUALITY|MOTION_BLUR|VOLUMETRIC_LIGHTING|SCREEN_SPACE_REFLECTION)": )[0-9]+/\11/' "$g"
  fi
  # Cutscene blur fix (found by RisenSamurai): under MoltenVK the forced dialogue depth of field draws blurry
  # cutouts over faces. Turn DoF off and flip the one byte that forces it (0x41 -> 0x7F), keeping a backup.
  # Steam puts the original exe back after a game update or a file check; the next launch re-applies this.
  [[ -f $g ]] && sed -i '' -E 's/("DEPTH_OF_FIELD": )[0-9]+/\10/' "$g"
  local exe="$DETROIT_DIR/DetroitBecomeHuman.exe"
  if perl -0777 -ne 'my $n = () = /\x41\xC7\x83\x40\x01\x00\x00\x31\x00\x00/g; exit($n == 1 ? 0 : 1)' "$exe" 2>/dev/null; then
    [[ -f $exe.before-dof-fix ]] || cp -p "$exe" "$exe.before-dof-fix"
    perl -0777 -pi -e 's/\x41(\xC7\x83\x40\x01\x00\x00\x31\x00\x00)/\x7F$1/' "$exe"
  fi
  # A crash or force quit while the game saves its shader cache costs a full recompile (6 to 10 minutes). Keep a copy of
  # the last good one and put it back. The copy is moved, not copied, so a bad one is tried only once.
  local bin="$c/VkPipelineCache.bin" good="$c/VkPipelineCache.doomvk-good"
  if [[ -s $bin && ! -e $c/CorruptedCache ]]; then
    [[ ! -e $good || $bin -nt $good ]] && cp "$bin" "$good.tmp" && mv -f "$good.tmp" "$good"
  elif [[ -s $good ]]; then
    mv -f "$good" "$bin" && rm -f "$c/CorruptedCache" && echo "doomvk: put back the saved shader cache"
  fi
  # With neither a cache file nor this marker the game spins on a black screen; the marker makes it rebuild.
  [[ -d $c && ! -e $c/VkPipelineCache.bin && ! -e $c/CorruptedCache ]] && touch "$c/CorruptedCache"
}

# Presses OK once on Detroit's "graphics card not officially supported" box (the game's only small window).
# Return is sent only if the game is still the front app at that moment, so it can't land in another app.
press_ok() {
  for i in {1..90}; do
    sleep 2
    for P in $(pgrep -f 'DetroitBecomeHuman.exe'); do
      r=$(osascript - "$P" 2>/dev/null <<'EOF'
on run argv
  tell application "System Events"
    set p to first process whose unix id is ((item 1 of argv) as integer)
    repeat with w in windows of p
      set {ww, hh} to size of w
      if ww < 1000 and hh < 500 then
        set frontmost of p to true
        delay 0.5
        if frontmost of p then key code 36
        return "tried"
      end if
    end repeat
  end tell
end run
EOF
)
      [[ $r == tried ]] && return
    done
  done
}

run_game() {  # $1 = mvk (MoltenVK 1.4.2, about 3x faster) or cx (CrossOver's own MoltenVK, the fallback)
  [[ $GAME == detroit ]] && press_ok &!
  # Paths go in the plain environment: CrossOver splits --env at spaces ("Application Support").
  CX_LIBVULKAN="$HERE/$1/libDoomVK.dylib" DOOMVK_ENV_FILE="$HERE/$GAME.env" \
    "$CX" --bottle "$BOTTLE" --wait --debugmsg -all,warn+seh --env "CX_GRAPHICS_BACKEND=wined3d" \
    "$EXE" $ARGS >> "$LOG" 2>&1
}

play() {
  [[ -f $LOG ]] && mv -f "$LOG" "${LOG%.log}-previous.log"  # reopening the game must not wipe the log of a freeze
  echo "=== $(date) ===" > "$LOG"
  local start=$SECONDS
  run_game mvk
  # Doom died at startup without showing 5 s of frames (so not the user quitting early): retry once on CrossOver's
  # MoltenVK. Never for Detroit: it doesn't run on that one, and switching driver makes it throw away its compiled shaders.
  if [[ $GAME == doom ]] && (( SECONDS - start < 75 )) && ! grep -aq ' fps |' "$LOG"; then
    echo "game exited after $((SECONDS - start))s, retrying with CrossOver's MoltenVK" >> "$LOG"
    sleep 5
    run_game cx
  fi
}

[[ $GAME == detroit ]] && detroit_fixes
if ! pgrep -qf 'Steam\\steam.exe'; then
  "$CX" --bottle "$BOTTLE" 'C:\Program Files (x86)\Steam\steam.exe' >/dev/null 2>&1 &!
  echo "Starting Steam..."
fi
# The games need a logged-in Steam; its web helper appears once the client is up.
for i in {1..90}; do pgrep -qf steamwebhelper && break; sleep 1; done
sleep 5
# From an app, stay in the foreground: macOS lets the OK press through only while the app that asked is running.
if [[ -n $DOOMVK_APP ]]; then play; else play &!; fi
echo "Starting (the game window may open behind others). You can close this window."
