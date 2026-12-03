/* The menu image the firmware carries (see scripts/fetch_menu.py), as it goes to the cartridge. */
    .section .rodata.menu_image, "a"
    .global menu_image_start
    .global menu_image_end
    .balign 4
menu_image_start:
    .incbin "menu/sc64menu.n64"
menu_image_end:
