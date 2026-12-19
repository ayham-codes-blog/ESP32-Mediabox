# No REQUIRES list: the main component can use every component in the build
idf_component_register(SRCS "main.c" "config.c" "storage.c" "net.c" "web.c" "files.c" "dav.c" "router.c" "tft.c" "pad.c" "hw.c" "log.c"
                       INCLUDE_DIRS "."
                       EMBED_TXTFILES "index.html")
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-error -Wno-format-truncation)
