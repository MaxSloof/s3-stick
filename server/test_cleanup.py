"""Run with: python3 server/test_cleanup.py"""
import unittest

from cleanup import clean_up
from clock_times import to_digits
from file_names import to_code

RAW = "Um, we meet at three, no, at two. Bring the the report."


def replies(*pieces, error=None):
    def llm(raw):
        yield from pieces
        if error:
            raise error
    return llm


class CleanUp(unittest.TestCase):
    def test_yields_whole_sentences_without_line_breaks(self):
        llm = replies("We meet", " at two.", " Bring", " the\nreport.")
        self.assertEqual(list(clean_up(RAW, llm)), ["We meet at two.", "Bring the report."])

    def test_first_sentence_does_not_wait_for_the_rest(self):
        llm = replies("We meet at two. ", error=AssertionError("read too far"))
        self.assertEqual(next(clean_up(RAW, llm)), "We meet at two.")

    def test_raw_when_llm_is_down_or_silent(self):
        self.assertEqual(list(clean_up(RAW, replies(error=OSError()))), [RAW])
        self.assertEqual(list(clean_up(RAW, replies(""))), [RAW])

    def test_raw_when_llm_answers_instead(self):
        self.assertEqual(list(clean_up(RAW, replies("Sure, I will add this to your calendar."))), [RAW])

    def test_failure_halfway_still_delivers_everything(self):
        out = list(clean_up(RAW, replies("We meet at two. Bri", error=OSError())))
        self.assertEqual(out, ["We meet at two.", f"[cleanup failed, original: {RAW}]"])

    def test_nothing_heard(self):
        self.assertEqual(list(clean_up("", replies("Hello."))), [])

    def test_times_become_digits_after_the_check(self):
        llm = replies("The call is at four p.m. on Friday.")
        self.assertEqual(list(clean_up("The call is at three, no, at four p.m. on Friday.", llm)),
                         ["The call is at 16:00 on Friday."])

    def test_spoken_or_digit_times_from_the_llm_become_24_hour(self):
        spoken = "I need to leave at about six thirty this evening."
        for reply in [spoken, "I need to leave at about 6:30 this evening.", "I need to leave at about 6.30 this evening."]:
            self.assertEqual(list(clean_up(spoken, replies(reply))), ["I need to leave at about 18:30 this evening."])

    def test_dutch_apostrophes(self):
        for spoken in ["Ik bedoel half acht s'avonds.", "Ik bedoel half acht ‘s avonds."]:
            self.assertEqual(list(clean_up(spoken, replies(spoken))), ["Ik bedoel 19:30 's avonds."])


    def test_file_names_with_or_without_backticks_from_the_llm(self):
        for reply in ["Open `include/secrets.h`.", "Open include/secrets.h."]:
            self.assertEqual(list(clean_up("Um, open include slash secrets dot h.", replies(reply))),
                             ["Open `include/secrets.h`."])


class FileNames(unittest.TestCase):
    def test_converts(self):
        for spoken, written in [
            ("include slash secrets dot h", "`include/secrets.h`"),
            ("Include slash secrets dot H.", "`include/secrets.h`."),
            ("Open main dot c p p.", "Open `main.cpp`."),
            ("in de read me dot md", "in de `README.md`"),
            ("server slash test punt py", "`server/test.py`"),
            ("source slash ble underscore keyboard dot cpp", "`source/ble_keyboard.cpp`"),
            ("platformio.ini and src/main.cpp", "`platformio.ini` and `src/main.cpp`"),
            ("config dot local dot json", "`config.local.json`"),
            ("main dot c and main dot h", "`main.c` and `main.h`"),
        ]:
            self.assertEqual(to_code(spoken), written)
            self.assertEqual(to_code(written), written)

    def test_leaves_other_text_alone(self):
        for text in ["Go to google dot com.", "Connect the dots and slash the prices.", "Version 3.5 is out.",
                     "Washington D.C. is far.", "We use Node.js here.", "Dat is het punt c.", "at four p.m. sharp",
                     "The secrets file is in the include folder."]:
            self.assertEqual(to_code(text), text)


class ClockTimes(unittest.TestCase):
    def test_converts(self):
        for spoken, written in [
            ("Om half zeven.", "Om 18:30."),
            ("om half negen", "om 8:30"),
            ("om half een", "om 12:30"),
            ("om kwart voor drie 's middags", "om 14:45 's middags"),
            ("om kwart voor acht 's avonds", "om 19:45 's avonds"),
            ("om half zes 's ochtends", "om 5:30 's ochtends"),
            ("om half een 's nachts", "om 0:30 's nachts"),
            ("om tien voor half drie", "om 14:20"),
            ("Om vijf over half twaalf", "Om 11:35"),
            ("om tien over vier", "om 16:10"),
            ("Vanavond om acht uur eten we", "Vanavond om 20:00 eten we"),
            ("vanochtend om half acht en vanavond om acht uur", "vanochtend om 7:30 en vanavond om 20:00"),
            ("om half 7", "om 18:30"),
            ("at half past six", "at 18:30"),
            ("at a quarter to eleven", "at 10:45"),
            ("at ten to nine", "at 8:50"),
            ("at six thirty in the morning", "at 6:30 in the morning"),
            ("We close at nine p.m.", "We close at 21:00."),
            ("at twelve a.m. sharp", "at 0:00 sharp"),
            ("three o'clock", "15:00"),
            ("at about six thirty this evening", "at about 18:30 this evening"),
            ("six thirty this evening", "18:30 this evening"),
            ("six-thirty tonight", "18:30 tonight"),
            ("half past eight in the morning", "8:30 in the morning"),
            ("at around a quarter past four", "at around 16:15"),
            ("om ongeveer half zeven", "om ongeveer 18:30"),
            ("at noon", "at 12:00"),
            ("twelve noon", "12:00"),
            ("at midnight", "at 0:00"),
            ("om middernacht", "om 0:00"),
            ("at 6:30 this evening", "at 18:30 this evening"),
            ("around 6.30 tonight", "around 18:30 tonight"),
            ("We start at 8.15 in the morning.", "We start at 8:15 in the morning."),
            ("The call is at 4:45 p.m.", "The call is at 16:45."),
        ]:
            self.assertEqual(to_digits(spoken), written)

    def test_leaves_other_numbers_alone(self):
        for text in ["Het duurt drie uur.", "een half uur", "half the price", "één voor één", "tien voor twee personen",
                     "five to ten people", "I have two questions.", "om de drie uur", "om 18:30", "anderhalf",
                     "two amazing days", "look at two options", "at 3.5 percent", "at 6:30", "six thirty people",
                     "the midnight train", "in the afternoon", "at about five", "Python 3.12 tonight"]:
            self.assertEqual(to_digits(text), text)


if __name__ == "__main__":
    unittest.main()
