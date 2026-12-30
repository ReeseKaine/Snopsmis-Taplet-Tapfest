SNOPSMIS-TAPLET-TAPFEST (unofficial)   version 0.2.0
====================================
A PC port of The Simpsons: Tapped Out.

This lets you play The Simpsons: Tapped Out on a Windows or Linux PC, offline, without any
server. It runs the game code from your own copy of the Android game (the APK file) on your
PC. Your towns are saved on your own computer.

This package contains no game files from EA. You need your own APK (see step 1). This is a
fan project and is not made, supported or approved by Electronic Arts or by the makers of
The Simpsons.

Made with A.I.: much of this program's code was written with the help of A.I.
(Claude, by Anthropic), directed and play-tested by the author.


NEW IN 0.2.0
------------
- Skip the tutorial: a new savegame can start right after the tutorial (see SKIP THE
  TUTORIAL below).
- A day to breathe: the town's date moves on at most once per real day, so new story no
  longer piles up right after the tutorial (see UPDATES IN ORDER below).
- Old events from before 2015 that showed up far too early in new towns now wait for their
  own date.


WHAT YOU NEED
-------------
- Windows 10 or 11 (64-bit), or 64-bit Linux.
- A graphics card whose driver supports OpenGL ES (most AMD and NVIDIA cards, and newer
  Intel ones, do).
- About 19 GB of free disk space: 12 GB for the DLC, and about 3 GB the game unpacks from
  it while you play (in data/files/dlc), plus the game files.
- The Android game, version 4.69.5, as an .apk or .xapk file.
- On Linux, for the game's videos (the intro and the movie viewer): ffmpeg. Most
  distributions have it as a package, for example "sudo apt install ffmpeg" on Ubuntu.
  Without it the game skips its videos. Windows needs nothing extra.


GETTING STARTED
---------------
Start the launcher:
  Windows: double-click Snopsmis-Launcher.exe
  Linux:   run ./Snopsmis-Launcher

1. GAME FILES: click "Import APK..." and choose your .apk or .xapk file. The launcher copies
   the parts it needs into the "data" folder. You only do this once.

2. DLC: click "Download". This fetches the game's extra content (events, characters,
   buildings, English and language-neutral files only, about 12 GB). It can take a while.
   You can close the launcher and click Download again later: it carries on where it
   stopped. If you already have the DLC files, click "Change folder..." and choose that
   folder instead. Keep the DLC folder: the game reads from it while you play. Nothing is
   downloaded while you play; the game never needs an update.

3. SAVEGAME: click "New" and type a player name (the email is optional and not sent
   anywhere). Each savegame is a separate player with its own town.

4. Click PLAY (or double-click the savegame).


VIDEO
-----
In the launcher's Video box:
  Display      Borderless fullscreen (covers the whole screen) or Window
  Resolution   Desktop (your screen's own resolution), 1920 x 1080, 1600 x 900 or 1280 x 720

The game's menus have a fixed size in pixels, so a lower resolution makes the menus bigger
(and the picture a little softer). The picture is always scaled to fit the screen or the
window, with black bars if the shapes differ. In the game, Alt+Enter or F11 switches between
window and fullscreen.

PC options (in the game: F10, or the button with three bars at the top right of the town):
  Interface size   100% down to 50%. Smaller menus and more of the town on the screen: the
                   game draws a bigger picture, which is scaled down to the window.
  Zoom out         how far the mouse wheel can zoom out: the game's own limit, 2x, 3x, 5x
                   or 10x farther (10x shows the whole map, with every land expansion).
  Display          switch between fullscreen and a window. A window can be maximized and
                   minimized with its usual buttons; "Minimize the game" also works from
                   fullscreen.
Size and zoom changes apply after a restart: the panel's "Restart now" button saves your
town and starts the game again. A very small interface size on a big screen asks a lot of the
graphics card; go back to a bigger size if the game becomes slow.


CONTROLS
--------
  Left mouse button    tap
  Drag with the mouse  scroll around the town
  Mouse wheel          zoom in and out (in the town, around the mouse pointer)
  Esc                  back (closes menus, like the Android back button)
  Alt+Enter or F11     window / fullscreen
  F10                  PC options (interface size, zoom out, display)
  Text boxes           type, then Enter to confirm or Esc to cancel; Ctrl+V pastes

During the opening tutorial the game does not let you zoom or scroll yet.

To quit, use the game's own Quit (or close the window). The game saves your town first,
then closes within a few seconds.

Music and sound effects: set them in the game's Options. A new savegame starts with music
at half volume and sound effects at full volume, as on Android.


SAVEGAMES
---------
The buttons under the savegame list:
  New          make a new player with a new town
  Rename       change the player name
  Copy         make a copy of a town (a backup, or to try something out)
  Delete       remove a savegame for good
  Import town  bring in a town file (for example a backup) as this player's town
  Folder       open the savegame's folder
  Donuts       buy donuts with the town's in-game money (close the game first).
               One donut costs 100 x the town's level: 500 at level 5, 5,000 at level 50.
               The town before the exchange is kept as land.before-exchange.pb.

Savegames are in data/profiles. To back up all your towns, copy that folder.


SKIP THE TUTORIAL

When you make a new savegame in the launcher, press "Skip tutorial" so it says YES. The
town then starts as it is right after the tutorial (level 5: the Simpsons' house, the
Kwik-E-Mart, the Brown House, the Flanders' house, Apu, Ned, the first land expansion),
with all the debris on your land already cleaned up and its cash and XP added.

How it looks: the game starts the tutorial, closes by itself after a few seconds, and the
launcher starts it again with the finished town. That happens once. (It only works for a
brand-new town; a town that has started the tutorial plays it as usual.)

UPDATES IN ORDER (THE TOWN'S OWN DATE)

On the live servers, new story arrived a few weeks at a time, over twelve years. Played
today, all of it would start at once. So every town you start now has its own date:

  - It starts on 1 March 2012, when the game came out, and runs at normal speed.
  - Each update's quests and shop items (buildings, decorations, characters) wait until
    the town's date reaches that update. After that, items still unlock at the level they
    always did.
  - When you have finished all story quests that are out (none left in your task list for
    two minutes), the date jumps to the next update or event, and its story begins.
  - A day to breathe: the date jumps at most once per real day (24 hours after the last
    jump, or after the town was started). So after the tutorial, and after each story,
    you have a day to earn money and XP for what just came out before anything new arrives.
  - Limited-time events run in their own dates, like they did live. If you finish an event's
    story early, the date moves on to what came next.
  - While an event's acts are still coming, the other new content (level updates, characters,
    buildings) waits: it comes once the story of the event's last act is finished. Other
    limited-time events still start on their own dates, so none is missed.
  - Level first: while a story that is out needs a higher level than yours, the date waits
    until you reach it. (The game came out with 20 levels, so a new town plays to level 20
    before the first update arrives.)
  - One update at a time: when two updates came out on the same day, the second comes once
    the first one's story is finished.
  - The date only moves forward. The launcher shows it next to each savegame.

The first start of a new town takes a little longer: the game reads the scripts of every
update in your DLC folder (125 versions) to learn when each quest came out. That is done
once and kept in data/files.

Towns started before this version keep the real date: everything is out at once for them.

Release dates come from the update list of the Simpsons Wiki (simpsonswiki.com). For updates
from before 2015 (version 4.13), which have no scripts of their own in the DLC folder, the
port takes the order from the DLC folder's update folders (3_0_0 ... 4_13_...) and the dates
from that list. For 2015 to 2017, quests and shop items get their own update's date, so the
updates arrive one by one as they did live. A few updates have no date on the list; they get
a date between their neighbours. To correct a date, make a text file data/release_dates.txt
with lines like

  Thanksgiving2014 2014-11-20
  WhackingDay 2013-04-10

(the update's name as in its DLC folder name, without the numbers in front and the code at
the end). The next start uses them. A few general quest files (for example the tutorial and
building-unlock quests) are not tied to one update; they are there from the start.

EVENT LOADING SCREENS (OPTIONAL)

The live game showed each event's own loading screen while the event ran. Those pictures are
not in the DLC. If you have your own copies, they can be shown by the town's date: put them
as PNG files in data/loading_screens/ with a list.txt next to them, one line each:
    2013-05-07 2013-05-21 Whacking_Day.png    (an event: shown between these dates)
    2013-03-01 - Second_Splash.png            (a regular screen: from this date on)
Events win over regular screens. Towns without the town's own date keep the game's screen.
The pictures should have no loading donut drawn in (the game adds its own).

EA ACCOUNTS
-----------
EA accounts are not used. If the game shows the EA login, it closes again with a short
message; just keep playing.


IF SOMETHING GOES WRONG
-----------------------
The game writes a log to logs/tsto.log. If the game stops with an error, the launcher tells
you, and that file shows what happened.

Windows may warn about these programs because they are new and not signed. That is the
usual warning for small projects.


FILES
-----
  Snopsmis-Launcher(.exe)        the launcher
  Snopsmis-Taplet-Tapfest(.exe)  the game (the launcher starts it)
  SDL3.dll / libSDL3.so          the SDL library (window, sound, input)
  fonts/                         the launcher's fonts
  licenses/                      licences of the parts listed below
  data/                          made by the launcher: game files from your APK, and your savegames
  dlc/                           made by the launcher: the downloaded DLC
  logs/                          the game's log
  launcher.cfg                   the launcher's settings


THANKS TO
---------
  SDL 3 (zlib licence)                   window, sound and input
  dynarmic (0BSD), with fmt, mcl,        runs the game's ARM code on a PC processor
    xbyak, Zydis, Zycore, robin-map
  Boost (Boost Software License)         used inside dynarmic
  zlib (zlib licence)                    compressed files
  stb_truetype (public domain)           font drawing in the launcher
  DejaVu fonts (free licence)            the launcher's text
  The Simpsons Wiki (simpsonswiki.com)   the release dates of the updates
The port's own code is under the MIT licence (licenses/tapped-out-pc-port.txt).
The licence texts are in the licenses folder.
