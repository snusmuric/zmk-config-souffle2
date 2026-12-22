Autocomplete model and engine attribution
=========================================

The packed `student.bin` weights are the `keyboard-36kb` model from
`makes-sense/keyboard-36kb`, as bundled by the following DMK commit:

https://github.com/aroum/dmk/commit/9c3e314e7682c4c75274059269c211539567912c

The portable inference engine (`model.c` and `model.h`) is from Halo at:

https://github.com/narasim-teja/halo/tree/197ccdf4cb75ca472892194ec503da7a52685701/makes_sense/firmware/engine

The engine is under the Halo License in `LICENSE.halo`, which supplements
Apache 2.0. The model weights are under Apache 2.0. The ZMK behavior adapter
and build integration in this userspace module are separate project code.
