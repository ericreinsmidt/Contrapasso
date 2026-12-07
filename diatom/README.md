# diatom, in Contrapasso

The libretro frontend that runs Contra, copied in from diatom
(f006ccc) on 2026-12-07 and Contrapasso's own from
then on. Built with the RG DS Plus port:

```sh
make PORT=rgdsplus
```

which Contrapasso's Buildroot package (`buildroot/package/contrapasso-diatom`)
does with the image's compiler and libraries. `port/rgdsplus.c` says what the
port does; `src/watch.c` is the RAM watches the TV asks for.
