# PROMPTLOG -- Jordan Gama

> **Draft outline.** The "What happened" lines come from Jordan's own Claude Code transcripts (session ids below). The **annotation** under each one has to be Jordan's own words, because the defense asks him to explain one of these judgment calls live (handout section 11). Delete this note when done.

Handout section 12 asks for 6–10 annotated episodes, including:

- [ ] one revised plan
- [ ] one rejected diff
- [ ] one tool-output debugging loop with real hardware evidence
- [ ] one review of your partner's work

Transcripts: `transcripts/e57dd3bb-92b2-4c8a-b482-add41b3996f6.jsonl` (Oct 26–28, M3 sensors) and `transcripts/5f447d2c-c952-43a0-9503-d67a26e2df5e.jsonl` (Dec 2–3, interface).

---

## 1. Debugging the PIR on the real Pi (tool-output loop, real hardware evidence)

**When:** Oct 27, 03:20–04:08, session e57dd3bb.

**What happened:** `pird` saw nothing ("empty stack"). Evidence pasted into the session, step by step:
- `gpiodetect` listed `gpiochip0 [pinctrl-bcm2835] 54 lines`.
- `gpioinfo` couldn't find line 17.
- A pin diagram showed the PIR's 3-pin plug was on physical pins 2, 4, 6, not the pins the code expected.
- The plug moved to pins 15, 17, 19 (S-V-G).
- `pinctrl get 10` showed GPIO10, the PIR's new ground, as `ao -- | lo` (SPI MOSI), not a plain output.
- Adding `gpio=10=op,dl` to `config.txt` made it an output, and the PIR worked.
- Then `./build/pird --stdout` gave "permission denied", and a link error "undefined reference to gpio_in_close" followed.

The fix ended up in `config/pins.h` and the README.

**Annotation (Jordan):**

---

## 2. Python interface replaced with C (rejected diff)

**When:** Dec 2, 21:36–21:42, session 5f447d2c.

**What happened:** the interface the agent had produced was Python. Jordan rejected it: "all of that should be in C language btw nothing should be on Python. check the claude.md file". With Parker's approval, every Python file was replaced with C (commit `4aa9ba5 ui: replace the Python interface with C`).

**Annotation (Jordan):**

---

## 3. Choosing a command-line interface over the other options (revised plan)

**When:** Dec 2, 21:42–22:10, session 5f447d2c.

**What happened:** Jordan asked for the interface options the handout allows. After seeing them, he changed the plan: "let's do Command instead". The result is `bouquetctl` with `status`, `events` and `health`, plus a read-only LAN page.

**Annotation (Jordan):**

---

## 4. Keeping to the ownership boundary

**When:** Oct 27, 00:46–02:14, session e57dd3bb.

**What happened:** while building `pird` and `scaled`, Jordan scoped the agent twice: "Just focus on the implementation of PIR and scale" and "make sure not to do Parker stuff". After pulling `main`, he had it rework only the Makefile parts so the sensors built alongside Parker's code.

**Annotation (Jordan):**

---

## 5. Turning binary logs into plain English

**When:** Dec 2, 23:47–23:52, session 5f447d2c.

**What happened:** `logd` writes binary records. Jordan asked for a readable view through the interface, a Makefile target that runs everything, and a commands file. This became `bouquetctl events`, `make run` and COMMANDS.md, built after "Parker Agrees and do 1-4".

**Annotation (Jordan):**

---

## 6. Review of Parker's work (still needed)

No episode in these transcripts reviews Parker's code yet. Parker's PR #29 (`make soak48`) and PR #31 (`bouquetctl tare`/`calibrate`) are now merged. Jordan can still review either one in a Claude Code session in the CS370 folder, so the review lands in a transcript; `make soak48` is the better pick, since its results feed EVALUATION.md.

**Annotation (Jordan):**
