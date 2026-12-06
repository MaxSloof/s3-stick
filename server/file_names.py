"""Writes spoken file names as Markdown code: "include slash secrets dot h" becomes `include/secrets.h`."""
import re

# shortcut: only these extensions are recognised, add one when you miss it. A fixed list keeps "google.com" and "3.5" out.
EXTENSIONS = ("c cpp css csv h hpp html ini ino jpg js json jsx log md pdf png py rs sh sql swift toml ts tsx txt wav "
              "xml yaml yml").split()


def spelled(extensions):
    return "|".join(r"\s?".join(e) for e in sorted(extensions, key=len, reverse=True))  # also matches "c p p"


JOINERS = {"slash": "/", "underscore": "_", "dash": "-", "hyphen": "-", "dot": ".", "punt": "."}
WORD = r"(?:read me|\w+)"
FILE_NAME = re.compile(
    r"(?<![\w`/.@-])(?!(?:node|next|vue|three)(?:\.| dot )js\b)"  # those are products, not files
    rf"{WORD}(?:(?:\s(?:{'|'.join(JOINERS)})\s|[/.-]){WORD})*?"
    rf"(?:\sdot\s(?:{spelled(EXTENSIONS)})"
    rf"|\spunt\s(?:{spelled(e for e in EXTENSIONS if len(e) > 1)})"  # "het punt c" is Dutch for "point c"
    rf"|\.(?-i:{'|'.join(EXTENSIONS)}))"  # lowercase only, because of "D.C."
    r"(?![\w`/-]|\.\w|\s(?:slash|dot|underscore)\s)", re.IGNORECASE)


def write(match) -> str:
    name = match[0]
    if " " in name:  # spoken, so any capital is only there because a sentence started
        name = re.sub(rf"\s({'|'.join(JOINERS)})\s", lambda m: JOINERS[m[1]], name.lower())
        name = re.sub(r"\breadme(?=\.)", "README", name.replace(" ", ""))
    return f"`{name}`"


def to_code(text: str) -> str:
    return FILE_NAME.sub(write, text)
