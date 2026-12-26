# Concurrent Networked Card Game Server

A multiplayer card game server in C for Linux. Three to five players connect over TCP, take turns drawing cards, and the first to draw a King or an Ace wins.

Built for the Operating Systems course at Multimedia University (MMU), Malaysia, to practise processes, threads, shared memory and synchronisation.

## How it works

```mermaid
flowchart LR
    P1[Player 1] -- TCP --> C1[Process 1]
    P2[Player 2] -- TCP --> C2[Process 2]
    P3[Players 3 to 5] -- TCP --> C3[Processes 3 to 5]
    C1 & C2 & C3 <--> M[(Shared memory:<br/>deck, turn, players, log queue)]
    S[Scheduler thread] <--> M
    M --> L[Logger thread]
    L --> G[game.log]
    S --> F[scores.txt]
```

| Part | What it does |
| --- | --- |
| **One process per player** (`fork`) | A crash in one player's process stays separate from the server process |
| **Scheduler thread** | Gives turns in round-robin order and skips players who have left |
| **Logger thread** | Writes game events to `game.log`, so players don't wait for the disk |
| **Shared memory** | Holds the deck, the current turn and the player list |
| **Mutexes and condition variables** | Protect the shared data across processes and wake players when the turn changes |

## Quick start

You need Linux or WSL, GCC and Make.

```bash
git clone https://github.com/Dhanista7000/Concurrent-Networked-Board-Game-Interpreter.git
cd Concurrent-Networked-Board-Game-Interpreter/os-project-root
make
./server
```

Open a new terminal in the same folder for each player (three to five):

```bash
./client 127.0.0.1
```

To play on different computers, connect them to the same trusted network, run `hostname -I` on the server's computer, and use that address in place of `127.0.0.1`.

## How to play

| Type | Result |
| --- | --- |
| `DRAW` | Take a card. A King or an Ace wins the round |
| `PASS` | Skip your turn |
| Nothing for 30 seconds | Counts as `PASS`. After three missed turns in a row, you are removed |

The game starts when three players have joined. Up to five can play.

## Tests

```bash
make test
```

This needs Python 3 and a free port 8080. Twelve tests play real games on localhost, with the server built using AddressSanitizer and UndefinedBehaviorSanitizer.

They cover turn order, full-size messages, players who leave or stay silent, late answers, missed wake-ups, and ten games in a row.

## Problems we fixed

| Problem | Fix |
| --- | --- |
| A 1,024-byte message made the server write one byte past its buffer | Read one byte less |
| Everyone waited forever if a player left on their turn | Mark the player as gone and skip them |
| A turn signal sent too early was lost | Check the saved state in a loop, not only the signal |
| The game could freeze while saving the score | Save it from the scheduler, without holding the lock |
| A silent player blocked the game | Add a time limit for each turn |

## Known limits

- Messages are not encrypted and players don't sign in, so use it only on a trusted network.
- Player numbers are given in the order people join. There are no names or accounts.

## Project structure

```text
os-project-root/
├── src/
│   ├── server.c        Server, scheduler, logger and game rules
│   ├── client.c        Player program
│   └── common.h        Shared data and settings
├── tests/              Automated tests
└── Makefile
```

## Team

| Name | Main part |
| --- | --- |
| Dhanista Ragunathan | Server architecture and process management |
| Chong Soo Ting | Synchronisation and scheduling; December 2026 bug fixes and tests |
| Chan Ying Jie | Networking and client |
| Tew Jie Wen | Score saving, logger and game reset |

The December 2026 bug fixes and tests were written with help from an AI assistant (Claude).
