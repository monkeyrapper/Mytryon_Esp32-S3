cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(s3_monitor VERSION 0.2.2)
target_sources(app PRIVATE src/main.c src/config_store.c src/monitor.c src/network.c src/web.c src/checks.c src/provision.c)
generate_inc_file_for_target(app web/index.html ${ZEPHYR_BINARY_DIR}/include/generated/index.html.gz.inc --gzip)
zephyr_linker_sources(SECTIONS sections-rom.ld)
zephyr_linker_section(NAME http_resource_desc_monitor_service KVMA RAM_REGION GROUP RODATA_REGION)

