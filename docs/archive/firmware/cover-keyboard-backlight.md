# Optional cover keyboard backlight firmware patch

firmware/patches/optional/mu-silicium-v6.2/0010-pianoPkg-coverkbd-backlight-v6.2.patch is an optional source patch for the matching pianoPkg v6.2 tree. It sends the cover keyboard backlight command at attachment, retries one failed transfer, and reports the result. It contains no firmware binary or .fd image.

Apply it only to a clean checkout of the matching v6.2 source before building. Do not apply it to a different pianoPkg revision without reviewing the I2C protocol and confirming its command IDs. The normal firmware build does not apply this optional patch automatically.
