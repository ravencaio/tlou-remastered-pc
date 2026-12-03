# Extra Shadows

Enable the option under **Options → PC Settings → Display → Enable Extra Shadows**. It defaults to **OFF**, which uses the game's original lighting for the affected emitters. **ON** lets those lights cast dynamic shadows on characters and surrounding geometry. It can be GPU-intensive, especially in scenes with several overlapping shadow-casting lights.

## Runtime integration

1. Append `GOW3_PC_FIRE_SHADOWS` to the PC settings enum before its count sentinel. Read and persist `fire_shadows=0|1` in the port's existing settings code. Add a localized toggle immediately below Performance Overlay, using the menu's native binary binding.
2. In `src/probe.c`, install the guest-call redirects for CUSA00552 01.11. Verify the mapped ranges and original instruction bytes before writing each redirect. Keep the trampolines near the image and use the guest ABI. Work on aligned copies of light descriptors. In OFF, the hooks preserve the original submission and culling decisions.
3. At `0xA635E4`, intercept point-light submission and call the original constructor at `0xA638B0`. Enable omni shadow maps with flag `0x200` after classifying an eligible emitter. For persistent Molotov fire, match type 3 in the lower 24 bits, radius greater than 1.5, and the original RGB ratios. Preserve the upper flag byte and the source light's position, color, range and intensity. Matching only the stable flag bits prevents the transient upper byte from switching the shadow on and off.
4. For burning barrels, identify the authored exterior point light by type, range and warm RGB ratios. Move its origin up by 0.45 units and use the shared lantern profile (RGB 7.50 / 7.2894 / 4.9725, radius 4.5, intensity 0.60). Reduce the matching short-range interior fill to 25%. At `0xA97020`, allow the expanded light bounds to be evaluated even when the original emitter's view mask rejects it. Deduplicate recognized sources by world position and submit nearby ones before the per-view culling bounds are copied at `0xA970C6`. Dynamic discovery applies across chapters and four known barrel positions also have static anchors.
5. At the same per-view stage, submit the catalogued stationary lantern placements with an upward offset of 0.22 units. This makes their shadows independent of Joel's flashlight. For the kerosene model in Tommy's Dam, identify authored type-1 point lights of radius 2 with RGB near either 1.30 / 0.8717 / 0.40 or 1.00 / 0.758 / 0.50. The second palette was captured in the room with Ellie and Maria and at the pump-room lantern. Promote those native emitters in place with the shared lantern profile and the 16–24 unit shadow fade. Keep static per-view placements for pump-room lantern 5 at XYZ `(-3.89210, 6.31069, -4.48367)` and turbine-hall lantern 8 at `(-74.06360, 4.62890, -27.98560)`. The pump-room lantern 4 now uses its authored emitter.
6. At `0xA63897`, suppress the authored workbench spotlight when it matches a model-derived lamp origin. The per-view hook at `0xA970C6` submits the replacement point light.
7. In the Vulkan renderer, track indirect draws' reads of argument and count buffers after synchronization. Include indirect command reads in the read mask. Use the resolved texture descriptor after rebind and retain accumulated reader stages on same-layout reads. Leave the volumetric shader logic, constants and cache selection as provided by the port.

### Snow chapter fire barrels

The Cabin Resort variant matches warm point-light emitters near 12 authored fire-effect origins in the Lakeside Resort scene archive. It uses the same per-view shadow submission, height offset, radius and intensity as the existing barrels. The per-view cache carries the original RGB for these emitters, normalized to the shared profile's luminance, to keep the fire's yellow hue on the snow with Extra Shadows enabled. Other barrel and lantern profiles keep their existing colors.

For an ON/OFF comparison, stand beside a lit barrel in Cabin Resort and keep the camera in place. With ON, look for a projected shadow on the ground while the illuminated snow retains the original warm hue. The combined Windows package was confirmed in game with this change and the Joel volumetric flashlight Transition Fix.

### Rifle, shotgun and flamethrower lights

The point-light hook recognizes rifle and shotgun flashes by their shared RGB ratio and the flamethrower by its separate warm RGB ratio. The type, power and radius checks classify the emitters. The shadow flag and fade are applied to a copy of the descriptor, preserving the original color, intensity, range and timing.

Compare ON and OFF in Photo Mode during a shot from each weapon. Keep the same scene and expose a nearby floor or wall behind a character or prop so the projected shadow can be seen. The combined Windows ZIP was confirmed in game with all three effects.

### University signal flares

In the point-light hook at `0xA635E4`, match type 1 and unit power with green and blue each approximately 0.16904 times red. Two emitters use a 5.25-unit radius. The third uses 4.5 units and is identified near world position (140.180, 8.612, 35.247).

Apply the shared lantern shadow profile to the copied descriptor, preserving the original red hue and emitter position. Scale the lantern intensity by the flare's current red output divided by its measured peak of 1.42236, capped at 1, to retain the authored brightness animation. Use the 16–24 unit shadow fade and submit the result through the original point-light constructor. The existing Extra Shadows toggle controls all three emitters.

With CUSA00552 01.11, compare Extra Shadows ON and OFF in Photo Mode at all three flares. With ON, look for red light and projected shadows on nearby surfaces. All three were confirmed in the Windows test.

### Wall animation and character flashlights

Extend the scene spotlight hook at `0xA63897`, before the workbench case. Match the unshadowed projectors using the captured flags, RGB and power. The animation projector also requires its original 20-unit range.

| Projector | Flags | RGB | Power |
| --- | --- | --- | --- |
| Wall takedown animation | `0x00200001` | 1 / 1 / 1 | 3 |
| Bill's flashlight | `0x00200001` | 25.5 / 25 / 20 | 0.25 |
| Tess's flashlight | `0x00200001` | 50 / 50 / 50 | 1 |
| Henry and Ellie flashlights | `0x40200001` or `0x00200001` | 25.5 / 25 / 20 | 1 |
| Enemy handheld and weapon-mounted flashlights | `0x00200001` | 50 / 50 / 45 | 1 |

With Extra Shadows enabled, copy the scene spotlight descriptor, set the spotlight shadow bit `0x100` at offset `0x54`, and write the 16-to-24-unit shadow fade at offset `0x74`. Forward the copy to `0xA63FF0` with the original view mask. This preserves the source position, direction, cone, color, power and range.

Keep the point-light descriptor copy ahead of every effect-specific edit. Verify the rifle and shotgun flashes, flamethrower, Molotov and fire barrels still illuminate the scene and cast shadows alongside the new spotlights. In Photo Mode, compare the two Extra Shadows settings against a wall or floor, with Joel's flashlight off during the comparison. The combined Windows test was confirmed in game.

### Workbench lamps

Read the 11 named workbench placements from the campaign scene archives. For each placement, rotate the lamp's local offset (1.5906, 1.6041, -0.4975) by the actor yaw and add it to the actor position. Use the same omnidirectional shadow profile as the barrels, with radius 4.5, intensity 0.60, and equal RGB channels normalized to the lantern luminance. Keep the original projector when Extra Shadows is off.

Compare Extra Shadows ON and OFF at an upgrade bench with a prop between the bulb and the table. With ON, check for white illumination and a cast shadow on the work surface. The replacement uses the serialized campaign placements.

## Build and validate

Integrate the source changes into the full port checkout and configure the Windows CMake/Ninja toolchain with the port dependencies. Run `ninja -C gow3_pc/out/gpu gow3-probe` from the root when that directory is your configured build. Use the result with a CUSA00552 01.11 installation and retain the installed volumetric shader cache.

Compare ON/OFF at a Molotov fire, a barrel, both lantern models and a weapon workbench. Include the tabletop kerosene lantern in the pump-room fight before reaching Ellie and Maria. With ON, pan until the barrel itself is outside the frame while its lit floor remains visible. Toggle Joel's flashlight at a stationary lantern and check the volumetric beams with the same cache and graphics settings. Compare GPU frame time in the same scene to measure the cost. Set `TLOU_TRACE_FIRE_SHADOW_SELECTION=1` for classifier diagnostics and `TLOU_TRACE_FIRE_SHADOW_ATLAS=1` for the atlas counter. Add `TLOU_TRACE_DYNAMIC_BARRELS_ONLY=1` to exercise discovery without the four catalogued barrel anchors.

## Windows reference package

[Download TLOU-Remastered-Sombras-Extras-PR.zip](https://github.com/Guistevan/tlou-remastered-pc/releases/download/extra-shadows-pr-245/TLOU-Remastered-Sombras-Extras-PR.zip)

The ZIP contains the combined Windows executable and uses the DLLs from **Joel Volumetric Flashlight Windows 0.6.0 Transition Fix**. Close the game and launcher, back up `gow3_pc/out/gow3-probe.exe`, then extract and drag the ZIP's `gow3_pc` folder into the game folder. Relaunch and select **Enable Extra Shadows** in PC Settings. Restore the backup to uninstall.

## Visual comparison

OFF shows the game's original lighting. The screenshots are from the Windows reference build, which also displays the separate Joel flashlight option.

| Scene | ON | OFF |
| --- | --- | --- |
| Burning barrel | ![Barrel ON](images/barrel-on.jpg) | ![Barrel OFF](images/barrel-off.jpg) |
| Molotov fire | ![Molotov ON](images/molotov-on.jpg) | ![Molotov OFF](images/molotov-off.jpg) |
| Bill's basement lantern | ![Lantern ON](images/lantern-on.jpg) | ![Lantern OFF](images/lantern-off.jpg) |

![Enable Extra Shadows in PC Settings](images/pc-settings.png)
