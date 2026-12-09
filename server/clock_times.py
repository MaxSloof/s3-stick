"""Writes Dutch and English clock times as 24-hour digits: "half zeven" or "six thirty this evening" -> "18:30".
Also noon and midnight, and "6:30 p.m." that is already in digits. Small LLMs get this arithmetic wrong."""
import re

HOURS = {w: i % 12 + 1 for i, w in enumerate(
    "een twee drie vier vijf zes zeven acht negen tien elf twaalf "
    "one two three four five six seven eight nine ten eleven twelve".split())}
HOURS["één"] = 1
HOURS.update({str(h): h for h in range(1, 13)})
HOURS.update({f"0{h}": h for h in range(1, 10)})
MINUTES = {"vijf": 5, "tien": 10, "kwart": 15, "twintig": 20, "five": 5, "ten": 10, "quarter": 15, "twenty": 20,
           "twenty-five": 25, "twenty five": 25, "fifteen": 15, "thirty": 30, "forty-five": 45, "forty five": 45}

H = r"(?P<h>een|één|twee|drie|vier|vijf|zes|zeven|acht|negen|tien|elf|twaalf|1[0-2]|[1-9])\b(?! ?[.:,]?\d)"
H_EN = r"(?P<h>one|two|three|four|five|six|seven|eight|nine|ten|eleven|twelve|1[0-2]|[1-9])\b(?! ?[.:,]?\d)"
# A word like "about" may sit between "at" and the time: "at about six thirty".
ABOUT = r"(?:(?:about|around|roughly|approximately|exactly|precisely|ongeveer|zo'n|rond|precies) )?"
OM = rf"(?P<pre>\b(?:om|rond|tegen|vanaf) {ABOUT})"
AT = rf"(?P<pre>\b(?:at|by|around|until|till|before|after|from) {ABOUT})"
PRE = rf"(?P<pre>\b(?:at|by|around|until|till|before|after|from|om|rond|tegen|vanaf) {ABOUT})"
AMPM = r"(?: ?(?P<ampm>[ap])\.?m\b\.?)"
UUR = r"(?: uur\b)?"
END = rf"(?:{AMPM}| o'clock\b)?"
# Right behind the time: "six thirty this evening", "six thirty tonight".
SAYS_WHEN = r"(?= (?:this |tomorrow |in the |on \w+ )?(?:morning|afternoon|evening|night)\b| tonight\b)"
# "vijf voor twaalf" or "five to ten" can also be a count, so those need a word like "om" or "at" in front.
PATTERNS = [(re.compile(p, re.I), offset) for p, offset in [
    (rf"\b(?P<m>vijf|tien) voor half {H}{UUR}", lambda m: -30 - m),
    (rf"\b(?P<m>vijf|tien) over half {H}{UUR}", lambda m: -30 + m),
    (rf"\bhalf {H}{UUR}", lambda m: -30),
    (rf"\b(?P<m>kwart) voor {H}{UUR}", lambda m: -m),
    (rf"\b(?P<m>kwart) over {H}{UUR}", lambda m: m),
    (rf"{OM}(?P<m>vijf|tien|twintig) voor {H}{UUR}", lambda m: -m),
    (rf"{OM}(?P<m>vijf|tien|twintig) over {H}{UUR}", lambda m: m),
    (rf"{OM}{H} uur\b", lambda m: 0),
    (rf"\bhalf past {H_EN}{END}", lambda m: 30),
    (rf"\b(?:a )?(?P<m>quarter) to {H_EN}{END}", lambda m: -m),
    (rf"\b(?:a )?(?P<m>quarter) past {H_EN}{END}", lambda m: m),
    (rf"{AT}(?P<m>five|ten|twenty[- ]five|twenty) to {H_EN}{END}", lambda m: -m),
    (rf"{AT}(?P<m>five|ten|twenty[- ]five|twenty) past {H_EN}{END}", lambda m: m),
    (rf"{AT}{H_EN}[- ](?P<m>fifteen|thirty|forty[- ]five)\b{END}", lambda m: m),
    (rf"\b{H_EN}[- ](?P<m>fifteen|thirty|forty[- ]five)\b(?:{AMPM}|{SAYS_WHEN})", lambda m: m),
    (rf"\b(?:{PRE}|(?P<twelve>twelve ))(?P<noon>noon|midday|midnight|middernacht)\b", None),
    # Times the model or Parakeet already wrote in digits, "6:30" or "6.30": only with a day part, as
    # "at 6:30" alone could be either.
    (rf"{PRE}(?P<h>1[0-2]|0?[1-9])[:.](?P<md>[0-5]\d)\b{AMPM}?", lambda m: m),
    (rf"\b{H_EN}(?:{AMPM}| o'clock\b)", lambda m: 0),
]]
DAY_PARTS = re.compile(r"(?P<a>ochtend|morgens|morning)|(?P<n>nacht|at night)|(?P<p>middag|avond|afternoon|evening|tonight)", re.I)


def day_part(match) -> str:
    """'a', 'p' or 'n' (night) from "p.m." itself, a hint right behind the time, or the nearest other one. '' if none."""
    if match.groupdict().get("ampm"):
        return match["ampm"].lower()
    hints = list(DAY_PARTS.finditer(match.string))
    behind = [d for d in hints if d.start() >= match.end()]
    before = [d for d in hints if d.end() <= match.start()]
    if behind and re.fullmatch(r" (in the |in de |'s |\w*)", match.string[match.end():behind[0].start()]):
        return behind[0].lastgroup
    nearest = before[-1:] or behind[:1]
    return nearest[0].lastgroup if nearest else ""


def to_digits(sentence: str) -> str:
    for pattern, offset in PATTERNS:
        def replace(match):
            groups = match.groupdict()
            if groups.get("noon"):
                t = 0 if groups["noon"].lower() in ("midnight", "middernacht") else 720
                return f"{groups.get('pre') or ''}{t // 60}:{t % 60:02}"
            minutes = int(groups["md"]) if groups.get("md") else MINUTES[groups["m"].lower()] if groups.get("m") else 0
            t = (HOURS[groups["h"].lower()] * 60 + offset(minutes)) % 720
            part = day_part(match)
            if groups.get("md") and not part:
                return match[0]
            # Without a hint, 12:00-18:59 is more likely than the middle of the night or an early start.
            if part == "p" or (part == "n" and t >= 360) or (not part and t < 420):
                t += 720
            rest = match.string[match.end():]
            full_stop = "." if match[0].endswith(".") and re.match(r"$| [A-Z]", rest) else ""  # "p.m." ending a sentence
            return f"{groups.get('pre') or ''}{t // 60}:{t % 60:02}{full_stop}"
        sentence = pattern.sub(replace, sentence)
    return sentence
