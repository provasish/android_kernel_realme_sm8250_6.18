### AnyKernel3 Ramdisk Mod Script
## osm0sis @ xda-developers

### AnyKernel setup
# begin properties
properties() { '
kernel.string=El-Diablo by provasish
do.devicecheck=1
do.modules=0
do.systemless=1
do.cleanup=1
do.cleanuponabort=0
device.name1=RMX3371
device.name2=RE54E4L1
device.name3=spartan
device.name4=
device.name5=
supported.versions=
supported.patchlevels=
'; } # end properties

### AnyKernel install
# begin attributes
attributes() {
set_perm_recursive 0 0 755 644 $ramdisk/*;
set_perm_recursive 0 0 750 750 $ramdisk/init* $ramdisk/sbin;
} # end attributes


## boot shell variables
block=/dev/block/bootdevice/by-name/boot;
is_slot_device=auto;
ramdisk_compression=auto;
patch_vbmeta_flag=auto;

# import functions/variables and setup patching - see for reference (DO NOT REMOVE)
. tools/ak3-core.sh && attributes;

# save_boot: keep a copy of the boot image that is about to be replaced
save_boot() {
  local dir to;
  for dir in /data/media/0 /external_sd /usb_otg /usb-otg; do
    grep -q " ${dir%/media/0} " /proc/mounts || continue;
    to=$dir/boot-before-6.18.img;
    # a second flash must not replace the copy of the kernel that worked
    if [ -s $to ]; then
      ui_print " " "Boot backup from an earlier flash kept:" "$to";
      return 0;
    fi;
    if cp -f $bootimg $to 2>/dev/null && sync && cmp -s $bootimg $to; then
      chmod 664 $to;
      chown 1023:1023 $to 2>/dev/null;
      ui_print " " "Old boot image saved to:" "$to";
      return 0;
    fi;
    rm -f $to 2>/dev/null;
  done;
  ui_print " " "WARNING: the old boot image could NOT be saved." "Keep the zip of your old kernel at hand.";
  return 1;
}

# boot install
dump_boot; # use split_boot to skip ramdisk unpack, e.g. for devices with init_boot ramdisk

save_boot;

# files the 5.15 kernel zip put into the ramdisk
rm -rf $ramdisk/lib/modules/5.15 $ramdisk/eld;
rmdir $ramdisk/lib/modules $ramdisk/lib 2>/dev/null;
rm -f $ramdisk/placeholder;

# The kernel brings its own options; words on this line win over them, so drop
# what the 4.19 and 5.15 kernels left here.
patch_cmdline "androidboot.console=ttyMSM0" "";
patch_cmdline "console=ttyMSM0" "";
patch_cmdline "earlycon=msm_geni_serial" "";
patch_cmdline "video=vfb:" "";
patch_cmdline "msm_rtb.filter=" "";
patch_cmdline "sm8250.ufs_no_pm=" "";
patch_cmdline "sm8250.selinux_lazy_label=" "";
patch_cmdline "sm8250.odm_manifest_dsds=" "";
patch_cmdline "oplus_kmsg_wb.crash_log=" "";
patch_cmdline "oplus_kmsg_wb.freeze_diag=" "";
patch_cmdline "msm_drm.splash_trace=" "";
patch_cmdline "initcall_debug" "";
patch_cmdline "log_buf_len=" "";
patch_cmdline "firmware_class.path=" "";
patch_cmdline "androidboot.hardware=" "androidboot.hardware=qcom";
patch_cmdline "androidboot.memcg=" "androidboot.memcg=1";
patch_cmdline "androidboot.usbcontroller=" "androidboot.usbcontroller=a600000.dwc3";
patch_cmdline "androidboot.boot_devices=" "androidboot.boot_devices=soc/1d84000.ufshc";

vbmeta_disable_verification;

write_boot;
