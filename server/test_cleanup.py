"""Run with: python3 server/test_cleanup.py"""
import unittest

from cleanup import clean_up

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


if __name__ == "__main__":
    unittest.main()
