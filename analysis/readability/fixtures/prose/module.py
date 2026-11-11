"""A fixture of the prose check: the docstring -- with a dash -- and a comment from phase 2 (R17)."""

DATA = """a -- b in a data literal is not a docstring (phase 9)"""


def function():
    # A comment with a nested (parenthesis (inside)) and nothing else.
    return "a -- b in a string is not read"
