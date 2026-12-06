Generator -- how ../probescene.c and ../../Reference/ are made
==============================================================

These two programs make the probe's built-in data (../probescene.c: the
scene as an RZZT stream, the core id it was made for, the reference's sums
and Reflector's default tone map) and the files in ../../Reference and
../../Scene. They are here so it is clear what the data is and where it
comes from; they build and run only inside Reflector's own tree
(github.com/bubbob42/Reflector, a private repository), because they use
Reflector's renderer and its host tools:

  probe_scene.sh  1. host_wire (Reflector's host build) loads
                     examples/Showcase.rsd as Reflector does, prepares it
                     and writes the RZZT stream reflectorzz.library is
                     given (Scene/Showcase.rzzt);
                  2. rzzhost replays that stream with the card kernel's own
                     code and saves its picture: the reference
                     (Reference/Showcase.rzzp); it must equal host_wire's
                     own render of the scene;
                  3. probegen.c turns both into probescene.c and the
                     reference PPM, and checks the probe's toning (what TO
                     writes) against Reflector's Tone_Convert on every
                     pixel; Digests.txt gets the sums and SHA-256s.

Reflector's build runs it again whenever the renderer changes, so the data
and the library always come from the same core: the library refuses a
probe whose core id is not its own (RZZERR_COREID). ../../Reference/
Digests.txt names the Reflector commit the drawer was built from, and
"make test" in .. checks probescene.c against the files.
