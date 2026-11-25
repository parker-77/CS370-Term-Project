"""Read-only status reader for the bouquet box (the interface layer, Python 3 stdlib only).

It reads what the C core already produces and never writes, locks, signals or
connects to anything the core owns. No graded mechanism lives here: detection,
matching and verdicts all happen in the core; this package only reports them.
"""
