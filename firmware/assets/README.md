The Wi-Fi setup page uses the official Strands Agents [frog-hop.svg](https://github.com/strands-agents/harness-sdk/blob/0b68b8aa5113709f3bf3aaab72a434752ce2330c/site/src/assets/nav/frog-hop.svg). See the accompanying Apache 2.0 license and copyright notice.

The display uses a flat Tamagotchi-style frog painted on a 27 by 22 cell grid. Each cell is enlarged exactly eight times. Edit the palette, cells, poses, and costumes in `render_frog.py`, then run `uv run assets/render_frog.py` from the firmware directory. The script writes the inspectable SVG artwork and native LVGL image data. The firmware uses the bundled frames directly.

`charm-frog.svg` shows the idle pose. The theme artwork is `wizard-hat.svg`, `garden-crown.svg`, `astronaut-helmet.svg`, `orbit-star.svg`, `royal-crown.svg`, and `knight-helmet.svg`. The little star uses a seven-cell grid enlarged four times. All generated pixels use flat colors and fully opaque or transparent alpha.

`pet-heart.svg` and `food-fly.svg` use eight-cell grids enlarged four times. Their two 32 by 32 images follow the crown and knight images in `frog_costumes.argb8888`. Petting floats hearts above the frog, and feeding moves the fly toward the extended tongue.
