# Clear-out measurement (#832 S8)

Measures Clear-out's piles against the bars in #832 §4, from a recipe, with the real AI pack.
Nothing here reads the owner's library; a real library is measured only by the dry run below,
which gives counts and nothing about any one item.

## The fixture

```bash
python3 tools/clearout-eval/make_fixture.py --out <scratch>/clearout-fixture --per 6
```

Pillow draws the pictures (screens at exact device sizes, chats, camera-like photos with a camera
in EXIF, black and flat frames, blurred camera photos, WhatsApp-style forwards, and protected
plants that must never be shown: a screenshot rated 5 and a screenshot of a passport page) and FFmpeg makes
the clips (moving with sound, still and silent, still with sound, half a second, a screen
recording by name, a vertical download written by Lavf). Every file is dated 400 days back, and
`labels.csv` says which pile each belongs in, or `keep`.

## The run

1. Build `ai-bench` and the pack with a dev key, stage the models and sideload the pack into a
   scratch add-ons folder (docs/DEVELOPMENT.md, "AI pack"; the models step downloads CLIP).
2. Index the set and write the piles:

   ```bash
   MV_DEV_ADDONS_DIR=<scratch add-ons> MV_DEV_THUMBS_DIR=<scratch thumbs> \
     build/bin/ai-bench --addons <scratch add-ons> --index <scratch>/clearout-fixture \
     --clearout <scratch>/clearout.jsonl
   ```

   The first line is the dry run (`{"do":"counts"}`); then one line per pile with its keys.
3. Score it:

   ```bash
   python3 tools/clearout-eval/score.py --labels <scratch>/clearout-fixture/labels.csv \
     --report <scratch>/clearout.jsonl --json <scratch>/clearout-score.json
   ```

   It prints every pile's precision and recall, what was shown but should be kept and what was
   missed, then each bar: Likely junk >= 95 %, every named pile >= 85 %, black and pocket
   >= 97 %, screenshot recall >= 90 %, no blurred photo in Likely junk, nothing protected in any
   pile, and every pile the set expects finding at least half its items. It exits 1 when a bar is
   missed.

## Public sets

`score.py` takes any folder with a `labels.csv` (`file,expect,kind`; a set labelled only junk or
keep puts `junk` / `keep` in `expect`). Check each set's licence before downloading it, and keep
it outside the repository:

| Set | For | Licence to check |
|---|---|---|
| RICO (mobile UI screenshots) | screenshot and UI recall | CC BY 4.0 |
| A public blur set (e.g. the CERTH image blur set) | blur never in Likely junk | the set's own terms |
| COCO val2017 (the AI eval kit's recipe) | camera-photo negatives (`keep`) | CC BY 4.0 for the annotations; images per Flickr licence |
| Meme and receipt sets | memes, and receipts protected | check each one |

## On a real library

- **Dry run:** `{"do":"counts"}` through `clearout_json` (or `ai-bench --clearout` on a copy of
  an index) gives each pile's count and bytes, the protected count and why: no key, name or
  picture. A session may see these numbers; nothing else.
- **Bin rate:** every bin and keep is tallied per pile in `clearout.db` on the device (under the
  item's own pile, also when reviewed in Likely junk) and shown under "Your answers" in
  Clear-out. A pile with at least 20 answers and under 85 % bins is demoted: hidden until asked
  for, and never enough on its own for Likely junk. "Start again" clears the tallies. Nothing is
  sent anywhere.
