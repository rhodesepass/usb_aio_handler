#include "gadget.h"
#include "aio_log.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

#define CONFIGFS "/sys/kernel/config"
#define GROOT CONFIGFS "/usb_gadget/g1"
#define DISPLAY_ROOT CONFIGFS "/usb_gadget/epass-display"
#define ID_VENDOR "0x1D6B"
#define MS_VENDOR_CODE "0xcd"

/* 当前已 prepare 的 function（用于下次切换时拆除） */
static gadget_func_cfg_t s_cur;
static bool s_cur_valid;
static int s_frame_fd = -1;
/* 每次切换递增，打散 Windows 的描述符缓存 */
static unsigned s_bcd_device = 0x0100;

static bool wfile(const char *path, const char *val) {
    FILE *f = fopen(path, "w");
    if (!f) {
        log_debug("gadget: write %s: %s", path, strerror(errno));
        return false;
    }
    fputs(val, f);
    int r = fclose(f);
    return r == 0;
}

static void mkdir_q(const char *path) {
    if (mkdir(path, 0755) != 0 && errno != EEXIST)
        log_debug("gadget: mkdir %s: %s", path, strerror(errno));
}

static char *first_udc(char *buf, size_t cap) {
    DIR *d = opendir("/sys/class/udc");
    if (!d) return NULL;
    struct dirent *e;
    char *ret = NULL;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.') continue;
        snprintf(buf, cap, "%s", e->d_name);
        ret = buf;
        break;
    }
    closedir(d);
    return ret;
}

void gadget_unbind_udc(void) {
    if (s_frame_fd >= 0) close(s_frame_fd);
    s_frame_fd = -1;
    /* 解绑让阻塞在 ep read/write 的模块线程拿到 -ESHUTDOWN */
    wfile(GROOT "/UDC", "\n");
}

int gadget_bind_udc(void) {
    char udc[256];
    for (int i = 0; i < 3; i++) {
        if (!first_udc(udc, sizeof(udc))) {
            log_error("gadget: no UDC in /sys/class/udc");
            return -1;
        }
        if (wfile(GROOT "/UDC", udc)) {
            char path[300];
            snprintf(path, sizeof(path), "/sys/class/udc/%s/frame_number", udc);
            s_frame_fd = open(path, O_RDONLY | O_CLOEXEC);
            log_info("gadget: bound to %s", udc);
            return 0;
        }
        log_info("gadget: UDC bind failed (try %d): %s", i + 1, strerror(errno));
        usleep(200 * 1000);
    }
    return -1;
}

int gadget_frame_number(void) {
    if (s_frame_fd < 0) return -1;
    char text[32];
    ssize_t len = pread(s_frame_fd, text, sizeof(text) - 1, 0);
    if (len <= 0) return -1;
    text[len] = '\0';
    int frame;
    return sscanf(text, "%d", &frame) == 1 ? frame : -1;
}

/* 拆掉一个 function 的痕迹（config symlink + function 目录 + ffs mount） */
static void remove_function(const char *instance, const char *mount_pt) {
    char p[256];
    if (mount_pt && mount_pt[0]) {
        umount(mount_pt);
        rmdir(mount_pt);
    }
    snprintf(p, sizeof(p), GROOT "/os_desc/c.1");
    unlink(p); /* os_desc 关联，无则失败忽略 */
    snprintf(p, sizeof(p), GROOT "/configs/c.1/%s", instance);
    unlink(p);
    snprintf(p, sizeof(p), GROOT "/functions/%s", instance);
    rmdir(p);
}

/* 清掉 usbctl 或上次异常退出可能留下的所有已知 function */
static void remove_known_residue(void) {
    remove_function("ffs.greeter", "/dev/ffs-greeter");
    remove_function("ffs.mtp", "/dev/ffs-mtp");
    remove_function("ffs.epass", "/dev/ffs-epass");
    remove_function("ffs.fido", "/dev/ffs-fido");
    remove_function("ffs.ble", "/dev/ffs-ble");
    remove_function("ffs.plugin", "/dev/ffs-plugin");
    remove_function("acm.usb0", NULL);
    remove_function("rndis.usb0", NULL);
}

void gadget_teardown_all(void) {
    if (access(GROOT, F_OK) != 0) return;
    gadget_unbind_udc();
    if (s_cur_valid) remove_function(s_cur.ffs_instance, s_cur.ffs_mount);
    s_cur_valid = false;
    remove_known_residue();
    rmdir(GROOT "/configs/c.1/strings/0x409");
    rmdir(GROOT "/configs/c.1");
    rmdir(GROOT "/strings/0x409");
    rmdir(GROOT);
}

int gadget_cleanup_display(void) {
    if (access(DISPLAY_ROOT, F_OK) != 0 && errno == ENOENT) return 0;
    wfile(DISPLAY_ROOT "/UDC", "\n");
    if (umount("/dev/ffs-display") < 0 && errno != EINVAL && errno != ENOENT)
        return -1;
    rmdir("/dev/ffs-display");
    unlink(DISPLAY_ROOT "/os_desc/c.1");
    unlink(DISPLAY_ROOT "/configs/c.1/display");
    unlink(DISPLAY_ROOT "/configs/c.1/disk");
    unlink(DISPLAY_ROOT "/configs/c.1/input");
    rmdir(DISPLAY_ROOT "/functions/ffs.display");
    rmdir(DISPLAY_ROOT "/functions/mass_storage.disk");
    rmdir(DISPLAY_ROOT "/functions/hid.input");
    rmdir(DISPLAY_ROOT "/configs/c.1");
    rmdir(DISPLAY_ROOT "/strings/0x409");
    return rmdir(DISPLAY_ROOT);
}

static int skeleton(void) {
    mkdir_q(GROOT);
    if (access(GROOT, F_OK) != 0) {
        log_error("gadget: cannot create " GROOT);
        return -1;
    }
    wfile(GROOT "/idVendor", ID_VENDOR);
    wfile(GROOT "/bcdUSB", "0x0200");
    mkdir_q(GROOT "/strings/0x409");
    wfile(GROOT "/strings/0x409/manufacturer", "Rhodes Island");
    wfile(GROOT "/strings/0x409/product", "Electric Pass");
    mkdir_q(GROOT "/configs/c.1");
    mkdir_q(GROOT "/configs/c.1/strings/0x409");
    wfile(GROOT "/configs/c.1/strings/0x409/configuration", "Conf 1");
    wfile(GROOT "/configs/c.1/MaxPower", "120");
    return 0;
}

int gadget_init(void) {
    if (access(CONFIGFS "/usb_gadget", F_OK) != 0) {
        if (mount("none", CONFIGFS, "configfs", 0, NULL) != 0 && errno != EBUSY) {
            log_error("gadget: mount configfs: %s", strerror(errno));
            return -1;
        }
    }
    gadget_teardown_all();
    return skeleton();
}

static void set_app_serial(uint16_t product) {
    const char *path = GROOT "/strings/0x409/serialnumber";
    uint32_t sid[4];
    char serial[40];
    int fd = product == 0x0203 ?
        open("/sys/bus/nvmem/devices/sunxi-sid0/nvmem", O_RDONLY | O_CLOEXEC) : -1;
    ssize_t n = fd < 0 ? -1 : read(fd, sid, sizeof(sid));
    if (fd >= 0) close(fd);
    if (n != (ssize_t)sizeof(sid) || !(sid[0] | sid[1] | sid[2] | sid[3]) ||
        (sid[0] & sid[1] & sid[2] & sid[3]) == UINT32_MAX) {
        wfile(path, "\n");
        return;
    }
    /* Keep WebUSB grants tied to the same board as the RAM DFU session. */
    snprintf(serial, sizeof(serial), "EP-%08x%08x%08x%08x",
             sid[0], sid[1], sid[2], sid[3]);
    wfile(path, serial);
}

int gadget_prepare(const gadget_func_cfg_t *c) {
    char p[256], v[64], target[256];

    if (s_cur_valid) {
        remove_function(s_cur.ffs_instance, s_cur.ffs_mount);
        s_cur_valid = false;
    }

    snprintf(v, sizeof(v), "0x%04X", c->id_product);
    wfile(GROOT "/idProduct", v);
    /* g1 在模式间复用，切出蓝牙后必须恢复按接口匹配。 */
    if (!wfile(GROOT "/bDeviceClass", c->bluetooth ? "0xe0" : "0") ||
        !wfile(GROOT "/bDeviceSubClass", c->bluetooth ? "1" : "0") ||
        !wfile(GROOT "/bDeviceProtocol", c->bluetooth ? "1" : "0")) {
        log_error("gadget: cannot set device class");
        return -1;
    }
    snprintf(v, sizeof(v), "0x%04X", s_bcd_device++);
    wfile(GROOT "/bcdDevice", v);
    wfile(GROOT "/strings/0x409/product", c->product ? c->product : "Electric Pass");
    set_app_serial(c->id_product);

    snprintf(p, sizeof(p), GROOT "/functions/%s", c->ffs_instance);
    mkdir_q(p);
    if (access(p, F_OK) != 0) {
        log_error("gadget: mkdir function %s failed", c->ffs_instance);
        return -1;
    }
    snprintf(target, sizeof(target), GROOT "/functions/%s", c->ffs_instance);
    snprintf(p, sizeof(p), GROOT "/configs/c.1/%s", c->ffs_instance);
    if (symlink(target, p) != 0 && errno != EEXIST) {
        log_error("gadget: symlink %s: %s", c->ffs_instance, strerror(errno));
        return -1;
    }

    if (c->os_desc && access(GROOT "/os_desc", F_OK) == 0) {
        wfile(GROOT "/os_desc/use", "1");
        wfile(GROOT "/os_desc/b_vendor_code", MS_VENDOR_CODE);
        wfile(GROOT "/os_desc/qw_sign", "MSFT100");
        if (symlink(GROOT "/configs/c.1", GROOT "/os_desc/c.1") != 0 && errno != EEXIST)
            log_info("gadget: os_desc link: %s", strerror(errno));
    } else if (access(GROOT "/os_desc", F_OK) == 0) {
        wfile(GROOT "/os_desc/use", "0");
    }

    mkdir_q(c->ffs_mount);
    /* instance 名同时是 mount source，f_fs 靠它对上 functions/ffs.<x>（跳过 "ffs." 前缀） */
    const char *inst = c->ffs_instance;
    if (strncmp(inst, "ffs.", 4) == 0) inst += 4;
    if (mount(inst, c->ffs_mount, "functionfs", 0, NULL) != 0) {
        log_error("gadget: mount functionfs %s -> %s: %s", inst, c->ffs_mount, strerror(errno));
        return -1;
    }

    s_cur = *c;
    s_cur_valid = true;
    return 0;
}
