# The front end's own shaders, compiled

`TurnShaders`, `YCbCrProbe` and `FetchProbe` (`../../tools/ios27/metal2/*.metal`) as `.metallib`, which only Xcode's
`metal` makes. They are kept here so that the driver is built without a Mac (`../../mk-ios.sh` puts them into it).

After a change to a source, push the sources to the branch `metal-shaders`, where
`.github/workflows/metal-shaders.yml` compiles them on GitHub's Mac and commits the result, and take that:

    git fetch origin metal-shaders
    git checkout origin/metal-shaders -- graphics/mali/plugin/shaders
