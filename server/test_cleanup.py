"""Run with: python3 server/test_cleanup.py"""
import unittest

from cleanup import clean_up
from clock_times import to_digits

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

    def test_dutch_apostrophes(self):
        for spoken in ["Ik bedoel half acht s'avonds.", "Ik bedoel half acht ‘s avonds."]:
            self.assertEqual(list(clean_up(spoken, replies(spoken))), ["Ik bedoel 19:30 's avonds."])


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
        ]:
            self.assertEqual(to_digits(spoken), written)

    def test_leaves_other_numbers_alone(self):
        for text in ["Het duurt drie uur.", "een half uur", "half the price", "één voor één", "tien voor twee personen",
                     "five to ten people", "I have two questions.", "om de drie uur", "om 18:30", "anderhalf",
                     "two amazing days", "look at two options", "at 3.5 percent"]:
            self.assertEqual(to_digits(text), text)


if __name__ == "__main__":
    unittest.main()
