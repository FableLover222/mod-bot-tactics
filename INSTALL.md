# Installing mod-bot-tactics

This sets up a WotLK 3.3.5a server: AzerothCore + mod-playerbots + mod-bot-tactics + mod-arena-roster. The general
AzerothCore steps (tools, client data, databases) are the same as for any AzerothCore server. The
[AzerothCore installation guide](https://www.azerothcore.org/wiki/installation) explains them in detail.

## 1. Tools

- **Windows:** Visual Studio 2022 (C++ workload), CMake 3.16+, Git, MySQL 8.x, Boost 1.78+, OpenSSL 3.x.
- **Linux:** gcc 11+ or clang 14+, cmake, git, MySQL 8.x client and server, and the Boost, OpenSSL, readline and bzip2
  development packages. See the AzerothCore wiki for your distribution.

## 2. Get the source (four repositories, the exact branches below)

```
git clone -b fable https://github.com/FableLover222/azerothcore-wotlk.git
cd azerothcore-wotlk/modules
git clone -b fable https://github.com/FableLover222/mod-playerbots.git
git clone -b main  https://github.com/FableLover222/mod-bot-tactics.git
git clone -b main  https://github.com/FableLover222/mod-arena-roster.git
cd ..
```

All four are required. The core and mod-playerbots forks carry hooks that mod-bot-tactics uses, and mod-bot-tactics
compiles against mod-arena-roster. Stock AzerothCore or stock mod-playerbots will not compile it.

## 3. Build

**Linux:**
```
mkdir build && cd build
cmake .. -DCMAKE_INSTALL_PREFIX=$HOME/acore -DCMAKE_BUILD_TYPE=RelWithDebInfo -DTOOLS_BUILD=all -DSCRIPTS=static -DMODULES=static
make -j$(nproc) install
```

**Windows:** configure the source folder with the CMake GUI (or `cmake -G "Visual Studio 17 2022" -A x64 ..` in a
`build` folder). Open `AzerothCore.sln`, choose **RelWithDebInfo**, and build `ALL_BUILD`, then `INSTALL`.

## 4. Client data

Extract `dbc`, `maps`, `vmaps` and **`mmaps`** from a 3.3.5a (12340) client with the tools that come with the build.
The bots need mmaps: they find their way with them, including up ramps, bridges and ledges. Put the four folders where
`DataDir` in `worldserver.conf` points.

## 5. Databases and config

1. Create the MySQL user and the databases `acore_auth`, `acore_characters`, `acore_world` and `acore_playerbots` (see
   the AzerothCore and mod-playerbots wikis). With the default updater settings the server fills them on the first
   start, module SQL included.
2. In the install folder's `configs/`, copy `authserver.conf.dist` and `worldserver.conf.dist` (drop `.dist`) and set
   the database logins and `DataDir`.
3. In `configs/modules/`, copy every `*.conf.dist` to `*.conf`. That includes `playerbots.conf`,
   `mod_bot_tactics.conf` and `mod_arena_roster.conf`. Each option is explained in its file.

## 6. Start

Start `authserver`, then `worldserver`. The first start takes a while (databases, then bot creation). Point your client's
`realmlist.wtf` to the server and log in.

## Good to know

- **Bot count:** set `Playerbots.MinRandomBots` / `MaxRandomBots` to what your machine handles. Thousands of bots need a
  strong CPU and plenty of RAM.
- **Defaults:** the PvP brain (arenas, duels, battlegrounds, open world) and the PvP talent loadout are on, with the
  tuned parameter set. Everything else (raid conveniences, gate duels, city crowds, war bands, dampening ...) is off;
  each has its own switch in `mod_bot_tactics.conf`.
- **Level 60 or 70 servers:** set `Playerbots.RandomBotMaps` in `playerbots.conf` to the maps you use. The default
  `0,1,530,571` lets random bots teleport to Outland and Northrend as soon as their level fits (Hellfire Peninsula from
  58). `0,1` keeps them in the old world.
- **Arena ladder:** set `ArenaRoster.Enable = 1` in `mod_arena_roster.conf` for bot teams on the ladder, then use
  `.arenaroster poolinit`.
- **Problems:** look in `Server.log` first. Every system logs with a tag (`[Brain]`, `[PvpLoadout]`, `[ArenaRoster]`,
  `[Dampening]`, `[PetAuto]` ...).
