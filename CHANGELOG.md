# Changelog

## 0.2.1

- Scene changes: the camera now moves while the transition covers the screen, instead of after it. New setting in the Scenes tab, "When the camera moves": start of the transition, transition point (default) or end of the transition (previous behaviour), plus an offset in milliseconds. The transition point comes from the stinger settings, from the switch point of a fade to color, otherwise it is halfway through the transition. Per-scene transition overrides and Studio Mode are handled.

## 0.2.0

- Tours: go through chosen positions in order, with a pause on each one, once or on a loop.
- Travel time per position.
- Next and previous position (hotkeys, `/api/next`, `/api/prev`), stop the tour (`/api/tour/stop`).
- Discreet notice when a new version is out.
- Compact position and tour rows that expand on click.

## 0.1.2

- First public release.
