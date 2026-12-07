# scx_dj 🎧

**A Linux CPU scheduler that listens to music.**

[English](#english) · [עברית](#עברית)

---

## English

The idea came at a concert, when the whole crowd started clapping in perfect sync. A scheduler is just something that decides who gets the CPU, and when. So why not let the music decide?

`scx_dj` is a real Linux kernel scheduler built on [sched_ext](https://github.com/sched-ext/scx). It takes over every task on your machine and schedules them to the beat:

| Music   | What the scheduler does                                             |
|---------|---------------------------------------------------------------------|
| BPM     | Time slice = one beat ÷ `--division` (default: a sixteenth note)    |
| Beat    | Every CPU preempts whatever is running                              |
| Bass    | CPU-bound tasks jump the queue                                      |
| Treble  | Interactive tasks jump the queue                                    |
| Drop    | All CPUs preempt at once, then 1 ms slices for 2 s: the queue floods out |
| Silence | Plain FIFO. No boosts. Awkward quiet.                               |

Drum & bass means frantic context switching. Doom metal means near run-to-completion.

### How it works

```
 mic / song.wav ──▶ dj.py (userspace)            scx_dj.bpf.c (kernel, eBPF)
                    FFT, beat & BPM detection ──▶ dj_state BPF map ──▶ every scheduling decision
                    bass / treble / drop / silence
```

- **`dj.py`** does all the audio work (FFT, beat detection, BPM, bass/treble energy, drop and silence detection) and writes a small struct into a BPF map with `bpftool`.
- **`scx_dj.bpf.c`** is the scheduler. It only reads that map. No DSP in the kernel.
  - **Tasks:** a task that was preempted while still runnable counts as *CPU-bound*. A task that went to sleep on its own counts as *interactive*.
  - **Fairness:** a weighted virtual-time queue keeps things fair. A boost moves a task at most one slice forward and never accumulates.
  - **Beats:** they're delivered through `ops.tick`. Each CPU notices the new beat number and cuts off its current task.
- **Safety:** if anything goes wrong, sched_ext's watchdog unloads the scheduler and Linux falls back to its normal one. You can't brick your machine with this. (Ask us how we know.)

### Does it actually work?

Yes. Measured on a 4-CPU VM with 8 busy loops fighting for the CPUs, counting forced context switches per second:

| Setting                          | Expected | Measured |
|----------------------------------|---------:|---------:|
| 70 BPM → 215 ms slices           | ~19      | 21.8     |
| 172 BPM → 87 ms slices           | ~46      | 46.4     |
| 215 ms slices + 3.9 beats/s      | ~35      | 34.8     |
| Silence (FIFO), 87 ms slices     | ~46      | 46.2     |

### Quick start

You need Linux 6.12+ with `CONFIG_SCHED_CLASS_EXT=y`. Ubuntu 25.04+, Fedora 42+, Arch and CachyOS all have it. It was tested on Ubuntu 26.04 (kernel 7.0).

```bash
sudo apt install clang bpftool libbpf-dev git python3-numpy python3-soundfile python3-sounddevice
git clone https://github.com/AviadCohen24/scx_dj && cd scx_dj
make start                                       # builds, loads, prints "sched_ext: enabled"
sudo nice -n -10 python3 dj.py --file song.wav   # the music now schedules your machine
make stop                                        # back to the normal scheduler
```

Other ways to feed it:

```bash
sudo nice -n -10 python3 dj.py                             # listen to the microphone
sudo nice -n -10 python3 dj.py --file song.wav --no-play   # follow the song in real time, silently
python3 dj.py --dry-run --file song.wav                    # any OS (even Windows): just print what it hears
```

### Tips

- Run `dj.py` with `nice -n -10`. It starts one `bpftool` per beat, and on a busy machine a normal-priority `dj.py` falls behind the music.
- `--division 1` gives a whole beat per slice. Doom metal at 60 BPM then means one-second slices. Enjoy your desktop.
- No Linux machine? Any VM with a recent Ubuntu works: sched_ext runs fine under QEMU/KVM.
- `scx_dj` is loaded with plain `bpftool`, not scx's own loader, so `scx_dj.bpf.c` hardcodes `SCX_DSQ_LOCAL`.

### Ideas welcome

PRs very welcome:
- A "Mozart vs. Slayer: p99 wakeup latency" benchmark table
- Writing the map from Python directly instead of through `bpftool`
- The reverse direction: the scheduler *making* music, one note per context switch

---

<div dir="rtl">

## עברית

הרעיון נולד בהופעה, ברגע שכל הקהל מחא כפיים יחד בסנכרון מושלם. מתזמן (scheduler) הוא בסך הכול מי שמחליט מי מקבל את המעבד ומתי. אז למה שלא המוזיקה תחליט?

‏`scx_dj` הוא מתזמן אמיתי לקרנל של לינוקס, שבנוי על <span dir="ltr">sched_ext</span>. הוא משתלט על כל התהליכים במחשב ומתזמן אותם לפי הקצב:

| מוזיקה | מה המתזמן עושה |
|---|---|
| קצב (BPM) | אורך פרוסת הזמן = פעמה אחת חלקי <span dir="ltr">`--division`</span> (ברירת מחדל: שש־עשרית) |
| פעמה | כל מעבד עוצר את מה שרץ עליו |
| בס | תהליכים כבדי־חישוב עוקפים בתור |
| טרבל | תהליכים אינטראקטיביים עוקפים בתור |
| הדרופ | כל המעבדים עוצרים בבת אחת, ואז פרוסות של 1ms למשך 2 שניות, והתור כולו מתרוקן |
| שקט | תור FIFO רגיל, בלי בוסטים. שקט מביך. |

דראם אנד בייס פירושו החלפות הקשר מטורפות. דום מטאל פירושו שכל תהליך רץ כמעט עד הסוף.

### איך זה עובד

- **‏`dj.py`** עושה את כל עבודת האודיו: FFT, זיהוי פעמות, חישוב BPM, אנרגיית בס וטרבל, זיהוי דרופ ושקט. הוא כותב את התוצאה למפת BPF בעזרת <span dir="ltr">`bpftool`</span>.
- **‏`scx_dj.bpf.c`** הוא המתזמן עצמו, כתוב ב־eBPF. הוא רק קורא את המפה. אין עיבוד אודיו בקרנל.
  - **תהליכים:** תהליך שנעצר בכוח כשעוד רצה לרוץ נחשב *כבד־חישוב*. תהליך שהלך לישון מעצמו נחשב *אינטראקטיבי*.
  - **הוגנות:** תור לפי זמן וירטואלי משוקלל שומר על הוגנות. בוסט מקדם תהליך לכל היותר בפרוסה אחת ולא מצטבר.
- **בטיחות:** אם משהו משתבש, ה־watchdog של <span dir="ltr">sched_ext</span> מוריד את המתזמן ולינוקס חוזרת למתזמן הרגיל. אי אפשר להרוס את המחשב עם זה.

### זה באמת עובד?

כן. מדדנו על מכונה וירטואלית עם 4 מעבדים ו־8 תהליכים שנלחמים על המעבד, וספרנו החלפות הקשר כפויות בשנייה. הצפי והמדידה יצאו כמעט זהים (הטבלה המלאה בחלק האנגלי למעלה). למשל, ב־172 BPM ציפינו ל־46 החלפות בשנייה ומדדנו 46.4.

### התחלה מהירה

צריך לינוקס 6.12 ומעלה עם <span dir="ltr">`CONFIG_SCHED_CLASS_EXT=y`</span>. יש את זה באובונטו 25.04 ומעלה, פדורה 42 ומעלה, Arch ו־CachyOS. נבדק על אובונטו 26.04 (קרנל 7.0).

1. מתקינים את התלויות ומורידים את הפרויקט (הפקודות המדויקות ב־Quick start למעלה).
2. מריצים <span dir="ltr">`make start`</span> כדי לבנות ולטעון את המתזמן.
3. מריצים <span dir="ltr">`sudo nice -n -10 python3 dj.py --file song.wav`</span>, ועכשיו המוזיקה מתזמנת את המחשב.
4. מריצים <span dir="ltr">`make stop`</span> כדי לחזור למתזמן הרגיל.

אין לינוקס? <span dir="ltr">`python3 dj.py --dry-run --file song.wav`</span> עובד בכל מערכת הפעלה, גם בווינדוס, ורק מדפיס מה הוא שומע. כדי להריץ את המתזמן עצמו מספיקה כל מכונה וירטואלית עם אובונטו עדכנית.

### טיפים

- כדאי להריץ את <span dir="ltr">`dj.py`</span> עם <span dir="ltr">`nice -n -10`</span>. הוא מפעיל <span dir="ltr">`bpftool`</span> פעם בכל פעמה, ובמחשב עמוס הוא עלול לפגר אחרי המוזיקה.
- עם <span dir="ltr">`--division 1`</span> כל פרוסת זמן היא פעמה שלמה. דום מטאל ב־60 BPM אומר פרוסות של שנייה שלמה. בהצלחה עם הדסקטופ.

### רעיונות

נשמח ל־Pull Requests:
- טבלת בנצ'מרק "מוצרט נגד סלייר: לטנסי p99"
- כתיבה למפה ישירות מפייתון בלי <span dir="ltr">`bpftool`</span>
- הכיוון ההפוך: המתזמן *מנגן* מוזיקה, תו אחד על כל החלפת הקשר

</div>

---

## License

GPL-2.0 (required for sched_ext BPF programs).
