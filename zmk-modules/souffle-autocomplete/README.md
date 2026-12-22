# Souffle autocomplete behavior

This in-repository ZMK module provides a standalone, zero-parameter behavior:

```dts
&autocomplete
```

Bind it to any key in the keymap. It does not replace, intercept, or send Tab.
When pressed, it predicts and types the rest of the current word; if there is
no completion, it does nothing. Repeating the same trigger cycles through
alternative completions by deleting the suffix it just inserted and typing the
next candidate. Any other physical key press cancels cycling. The keymap
includes the behavior declaration but does not assign it to a key by default.

The central half tracks plain A–Z letters, spaces, and Backspace. Other keys or
modified typing clear the context. Inference runs locally on a low-priority
thread only when the behavior is pressed. The model assumes an English QWERTY
host layout and cannot inspect text already in the application.

The bundled model is 36,060 bytes in flash; its inference cache uses about
33 KB of RAM. Keep the two license files in `src/autocomplete/` with any
firmware distribution that includes this model.
