package local.zynpg.android;

import android.app.Activity;
import android.content.ComponentName;
import android.content.Intent;
import android.content.pm.PackageManager;

/** 打开手机自带的“车联宿主”App，让它在本机拉起 CarLife 手机端（MD）。 */
final class CarLifeHost {
    private CarLifeHost() {}

    private static boolean installed(Activity a, String pkg) {
        try {
            a.getPackageManager().getPackageInfo(pkg, 0);
            return true;
        } catch (Exception e) {
            return false;
        }
    }

    /** 尝试打开已安装的车联宿主，返回给用户看的提示文案。 */
    static String launch(Activity a) {
        // 小米 / Redmi：CarWith（HyperOS 4.1 起组件启动后端口延后出现，由 CarLifeLink 自动重试）
        if (installed(a, "com.miui.carlink")) {
            if (tryComponent(a, "com.miui.carlink", "com.miui.carlink.castfwk.usb.CarlifeAdbActivity")) {
                return "已打开小米 CarWith，请进入「百度 CarLife 无线连接」；连上后会自动开始 CarLife 投屏";
            }
            if (tryAction(a, "miui.intent.action.UCAR_CONNECT_SETTINGS", "com.miui.carlink")) {
                return "已打开小米 CarWith 连接设置，请进入百度 CarLife 无线连接；连上后会自动开始 CarLife 投屏";
            }
            if (tryComponent(a, "com.miui.carlink", "com.carwith.launcher.settings.phone.UCarScreenSettingsActivity")) {
                return "已打开小米 CarWith，请进入「百度 CarLife 无线连接」；连上后会自动开始 CarLife 投屏";
            }
            if (tryLaunch(a, "com.miui.carlink")) {
                return "已打开小米 CarWith，请手动进入「百度 CarLife 无线连接」；连上后会自动开始 CarLife 投屏";
            }
            return "检测到小米 CarWith，但自动打开失败；请手动打开 CarWith 的百度 CarLife 无线连接";
        }
        // OPPO / OnePlus / realme：Car+
        if (installed(a, "com.oplus.ocar")) {
            if (tryComponent(a, "com.oplus.ocar", "com.oplus.ocar.CarlifeActivity")) {
                return "已打开 OPPO Car+，请进入 CarLife 连接界面；连上后会自动开始 CarLife 投屏";
            }
            if (tryLaunch(a, "com.oplus.ocar")) {
                return "已打开 OPPO Car+，请手动进入 CarLife 连接界面；连上后会自动开始 CarLife 投屏";
            }
            return "检测到 OPPO Car+，但自动打开失败；请手动打开 Car+ 的 CarLife 连接界面";
        }
        // vivo / iQOO：Jovi InCar
        if (installed(a, "com.vivo.carlauncher")) {
            if (tryAction(a, "vivo.carlauncher.intent.action.CARLIFE_WLAN", "com.vivo.carlauncher")) {
                return "已打开 vivo Jovi InCar，请点击无线连接；连上后会自动开始 CarLife 投屏";
            }
            if (tryComponent(a, "com.vivo.carlauncher", "com.vivo.connectguide.activity.connect.CarLifeWlanConnectActivity")) {
                return "已打开 vivo Jovi InCar，请点击无线连接；连上后会自动开始 CarLife 投屏";
            }
            if (tryLaunch(a, "com.vivo.carlauncher")) {
                return "已打开 vivo Jovi InCar，请手动打开无线连接；连上后会自动开始 CarLife 投屏";
            }
            return "检测到 vivo Jovi InCar，但自动打开失败；请手动打开无线连接";
        }
        // 百度 CarLife+
        if (installed(a, "com.baidu.carlife")) {
            if (tryComponent(a, "com.baidu.carlife", "com.baidu.carlife.CarlifeActivity")) {
                return "已打开百度 CarLife+；连上后会自动开始 CarLife 投屏";
            }
            if (tryLaunch(a, "com.baidu.carlife")) {
                return "已打开百度 CarLife+；连上后会自动开始 CarLife 投屏";
            }
            return "检测到百度 CarLife+，但自动打开失败；请手动打开后返回";
        }
        return "未检测到已安装的车联宿主（小米 CarWith / OPPO Car+ / vivo Jovi / 百度 CarLife+），请安装并手动打开 CarLife 无线连接";
    }

    private static boolean tryComponent(Activity a, String pkg, String cls) {
        try {
            Intent i = new Intent();
            i.setComponent(new ComponentName(pkg, cls));
            a.startActivity(i);
            return true;
        } catch (Exception e) {
            return false;
        }
    }

    private static boolean tryAction(Activity a, String action, String pkg) {
        try {
            Intent i = new Intent(action);
            i.setPackage(pkg);
            a.startActivity(i);
            return true;
        } catch (Exception e) {
            return false;
        }
    }

    private static boolean tryLaunch(Activity a, String pkg) {
        try {
            PackageManager pm = a.getPackageManager();
            Intent i = pm.getLaunchIntentForPackage(pkg);
            if (i == null) return false;
            a.startActivity(i);
            return true;
        } catch (Exception e) {
            return false;
        }
    }
}