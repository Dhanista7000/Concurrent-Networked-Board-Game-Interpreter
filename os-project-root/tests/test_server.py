"""Regression tests for the game server. Run with: make test

Each test starts a real server, connects real TCP players, and fails if the
game stops moving. Only localhost is used.
"""
import os
import re
import signal
import socket
import subprocess
import tempfile
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SOURCES = [str(ROOT / "src" / name) for name in ("server.c", "persistence.c", "logger.c")]
PORT = 8080
STEP = 6  # seconds to wait for a turn before calling it a hang


def build(folder, name, *extra):
    target = Path(folder) / name
    subprocess.run(
        ["gcc", "-Wall", "-g", "-pthread", "-fsanitize=address,undefined",
         "-fno-omit-frame-pointer", *extra, "-o", str(target), *SOURCES, "-lrt", "-lpthread"],
        check=True, capture_output=True,
    )
    return target


class Player:
    def __init__(self):
        self.sock = socket.create_connection(("127.0.0.1", PORT), timeout=STEP)
        self.text = ""
        self.closed = False

    def read(self, timeout):
        self.sock.settimeout(timeout)
        try:
            data = self.sock.recv(4096)
        except (TimeoutError, socket.timeout):
            return
        except OSError:
            data = b""
        if data:
            self.text += data.decode()
        else:
            self.closed = True

    def wait_for(self, word, timeout=STEP):
        end = time.time() + timeout
        while word not in self.text:
            left = end - time.time()
            if left <= 0 or self.closed:
                return False
            self.read(left)
        self.text = self.text.split(word, 1)[1]
        return True

    def say(self, message):
        self.sock.sendall(message if isinstance(message, bytes) else message.encode())

    def leave(self):
        self.sock.close()
        self.closed = True


def whose_turn(players, timeout=STEP):
    """Return the index of the player who is told it is their turn, or None."""
    end = time.time() + timeout
    while time.time() < end:
        for index, player in enumerate(players):
            if player.closed:
                continue
            player.read(0.02)
            if "YOUR_TURN" in player.text:
                player.text = player.text.split("YOUR_TURN", 1)[1]
                return index
    return None


class ServerTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.build_dir = tempfile.TemporaryDirectory()
        cls.server = build(cls.build_dir.name, "server")
        cls.slow = build(cls.build_dir.name, "slow", "-include", str(ROOT / "tests" / "slow_start.h"))

        cls.quick = build(cls.build_dir.name, "quick", "-DTURN_SECONDS=1")

    @classmethod
    def tearDownClass(cls):
        cls.build_dir.cleanup()

    def start(self, binary=None):
        self.work = tempfile.TemporaryDirectory()
        self.output = open(Path(self.work.name) / "out.txt", "w+")
        self.process = subprocess.Popen(
            [str(binary or self.server)], cwd=self.work.name, start_new_session=True,
            stdout=self.output, stderr=subprocess.STDOUT)
        self.players = []
        self.addCleanup(self.stop)
        for _ in range(100):
            try:
                with open("/proc/net/tcp") as table:
                    if re.search(rf":{PORT:04X} \S+ 0A", table.read()):
                        return
            except OSError:
                pass
            time.sleep(0.05)
        self.fail("server did not start listening")

    def stop(self):
        for player in self.players:
            player.sock.close()
        try:
            os.killpg(self.process.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
        self.process.wait()
        self.output.close()
        self.work.cleanup()

    def join(self, count=3):
        group = []
        for _ in range(count):
            player = Player()
            self.players.append(player)
            self.assertTrue(player.wait_for("Welcome"), "player was not welcomed")
            group.append(player)
        return group

    def log(self):
        return (Path(self.work.name) / "out.txt").read_text(errors="replace")

    def play_until_win(self, group):
        """Everyone draws until somebody wins. Returns the winner's index."""
        for _ in range(60):
            turn = whose_turn(group)
            self.assertIsNotNone(turn, "the game stopped before anyone won")
            group[turn].say("DRAW")
            end = time.time() + STEP
            while time.time() < end:
                group[turn].read(0.2)
                if "YOU WON" in group[turn].text:
                    return turn
                if "YOU DREW" in group[turn].text:
                    group[turn].text = group[turn].text.split("YOU DREW", 1)[1]
                    break
        self.fail("nobody won")

    def test_turns_go_round_in_order(self):
        self.start()
        group = self.join(3)
        order = []
        for _ in range(9):
            turn = whose_turn(group)
            self.assertIsNotNone(turn, f"the game stopped after {order}")
            order.append(turn)
            group[turn].say("PASS")
        first = order[0]
        self.assertEqual(order, [(first + step) % 3 for step in range(9)])

    def test_full_size_message_stays_inside_the_buffer(self):
        self.start()
        group = self.join(3)
        turn = whose_turn(group)
        group[turn].say(b"A" * 1024)
        self.assertIsNotNone(whose_turn(group), "the game stopped after a 1024-byte message")
        self.assertNotIn("AddressSanitizer", self.log())

    def test_player_leaving_on_their_turn_does_not_stop_the_game(self):
        self.start()
        group = self.join(3)
        gone = whose_turn(group)
        group[gone].leave()
        seen = []
        for _ in range(4):
            turn = whose_turn(group)
            self.assertIsNotNone(turn, "the game stopped after a player left")
            seen.append(turn)
            group[turn].say("PASS")
        self.assertEqual(set(seen), {0, 1, 2} - {gone})

    def test_silent_player_loses_the_turn_and_the_game_goes_on(self):
        self.start(self.quick)
        group = self.join(3)
        silent = whose_turn(group)
        following = whose_turn(group)  # nobody answers the first turn
        self.assertEqual(following, (silent + 1) % 3, "the game waited for a silent player")
        self.assertTrue(group[silent].wait_for("TIME UP"), "the player was not told")
        group[following].say("PASS")
        self.assertEqual(whose_turn(group), (silent + 2) % 3)

    def play_with_one_silent(self, group, silent, turns):
        """Everyone but `silent` passes. Returns how often `silent` got the turn."""
        count = 0
        for _ in range(turns):
            turn = whose_turn(group)
            self.assertIsNotNone(turn, "the game stopped")
            if turn == silent:
                count += 1
            else:
                group[turn].say("PASS")
        return count

    def test_player_is_removed_after_three_missed_turns(self):
        self.start(self.quick)
        group = self.join(3)
        self.assertEqual(self.play_with_one_silent(group, 0, 15), 3)
        self.assertIn("REMOVED", group[0].text)
        self.assertTrue(group[0].closed, "the connection was left open")

    def test_answering_resets_the_missed_turns(self):
        self.start(self.quick)
        group = self.join(3)
        missed = 0
        while missed < 2:
            turn = whose_turn(group)
            self.assertIsNotNone(turn, "the game stopped")
            if turn == 0:
                missed += 1
            else:
                group[turn].say("PASS")
        while (turn := whose_turn(group)) != 0:
            self.assertIsNotNone(turn, "the game stopped")
            group[turn].say("PASS")
        group[0].say("PASS")  # two missed, then one answer
        self.assertEqual(self.play_with_one_silent(group, 0, 6), 2)
        self.assertNotIn("REMOVED", group[0].text)

    def test_late_answer_is_not_used_for_the_next_turn(self):
        self.start(self.quick)
        group = self.join(3)
        late = whose_turn(group)
        turn = whose_turn(group)
        group[late].say("DRAW")  # too late: the turn is already over
        while turn != late:
            self.assertIsNotNone(turn, "the game stopped")
            group[turn].say("PASS")
            turn = whose_turn(group)
        group[late].read(0.3)
        self.assertNotIn("YOU ", group[late].text, "the late DRAW was used")
        group[late].say("PASS")
        self.assertIsNotNone(whose_turn(group), "the game stopped")

    def test_turn_given_before_the_player_is_waiting_is_not_lost(self):
        self.start(self.slow)
        group = self.join(3)
        for _ in range(4):
            turn = whose_turn(group, timeout=10)
            self.assertIsNotNone(turn, "a wake-up was missed and the game stopped")
            group[turn].say("PASS")

    def test_second_round_starts_after_a_win(self):
        self.start()
        self.play_until_win(self.join(3))
        time.sleep(1.5)
        group = self.join(3)
        turn = whose_turn(group)
        self.assertIsNotNone(turn, "round 2 never started")
        group[turn].say("PASS")
        self.play_until_win(group)

    def test_ten_games_in_a_row(self):
        # The winner's process used to freeze at random while saving the score.
        self.start()
        for game in range(10):
            with self.subTest(game=game + 1):
                group = self.join(3)
                winner = self.play_until_win(group)
                for index, player in enumerate(group):
                    if index != winner:
                        self.assertTrue(player.wait_for("GAME OVER"), "the round did not close")
        scores = (Path(self.work.name) / "scores.txt").read_text().splitlines()
        self.assertEqual(len(scores), 10)

    def test_losing_players_are_told_and_released(self):
        self.start()
        group = self.join(3)
        winner = self.play_until_win(group)
        for index, player in enumerate(group):
            if index != winner:
                self.assertTrue(player.wait_for("GAME OVER"), "a losing player was left waiting")

    def test_new_game_after_everyone_leaves(self):
        self.start()
        group = self.join(3)
        for _ in range(3):
            turn = whose_turn(group)
            self.assertIsNotNone(turn, "the game stopped while players were leaving")
            group[turn].leave()
        time.sleep(0.5)
        self.assertIsNotNone(whose_turn(self.join(3)), "a new game never started")


if __name__ == "__main__":
    unittest.main(verbosity=2)
