"""Record a person's play: the bot loads the save (Continue menu), then
hands the game to the keyboard/gamepad and logs every frame's buttons, room,
position, facing, ui and HP to OUT/manual.log. For moves the bot cannot find
by itself (9/13's gap jump came from such a recording).

Run: python3 port/tools/record_play.py --window --load build-pc/qa/card-9-17.mcd \
         --frames 200000 --out build-pc/qa/manual
"""
import sys, os
import bot
NAMES = ["L2", "R2", "L1", "R1", "tri", "O", "X", "SQ", "sel", "L3", "R3", "start",
         "up", "right", "down", "left"]

class Rec(bot.Bot):
    manual = False
    out = None
    def decide(self, s):
        f = s["frame"]
        if not self.manual:
            # Hand over once the loaded game is in the field.
            if s.get("in_game") and s.get("room") and s.get("ui") == 1 and "pos" in s:
                self.manual = True
                print("HANDOVER at frame", f, s.get("room"), flush=True)
            else:
                return super().decide(s)
        if self.out is None:
            self.out = open(os.path.join(OUT, "manual.log"), "w")
        k = s.get("keys", 0)
        keys = "+".join(n for i, n in enumerate(NAMES) if k >> i & 1) or "-"
        self.out.write("%d %s %s pos=%s facing=%s ui=%s hp=%s\n" % (
            f, s.get("room"), keys, s.get("pos"), s.get("facing"), s.get("ui"), s.get("hp")))
        if f % 60 == 0:
            self.out.flush()
        return 0

OUT = sys.argv[sys.argv.index("--out") + 1] if "--out" in sys.argv else \
    os.path.join(bot.ROOT, "build-pc", "qa", "bot")
os.makedirs(OUT, exist_ok=True)
bot.BOT_CLASS = Rec
bot.main()
