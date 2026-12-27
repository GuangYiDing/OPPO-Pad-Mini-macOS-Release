package com.opd2515.switchtomac;

import android.app.Activity;
import android.app.AlertDialog;
import android.graphics.Color;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.Process;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.View;
import android.view.Window;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;
import android.widget.Toast;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.InputStreamReader;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

public class MainActivity extends Activity {

    private static final String EFISP_DEV = "/dev/block/by-name/efisp";
    private static final String UNIXNU_ESP_DEV = "/dev/block/by-name/unixnu_esp";
    private static final String UNIXNU_EFI = "/mnt/vendor/persist/efisp/UniXNU.efi";
    private static final String ABL_NORMAL_EFI = "/mnt/vendor/persist/efisp/ABL_normal.efi";
    private static final String BOOTENTRIES = "/mnt/vendor/persist/efisp/BOOTENTRIES";

    private final ExecutorService executor = Executors.newSingleThreadExecutor();
    private final Handler mainHandler = new Handler(Looper.getMainLooper());

    private TextView tvRootStatus;
    private TextView tvEfispStatus;
    private TextView tvEspStatus;
    private TextView tvCurrentDefault;
    private Button btnSwitchMac;
    private Button btnSetAndroid;

    private boolean hasRoot = false;
    private boolean efispValid = false;
    private boolean macReady = false;
    private long efispSize = 0L;
    private String lastBootEntries = "";
    private String currentSlot0 = "";

    private static class ShellResult {
        final int code;
        final String out;
        ShellResult(int code, String out) {
            this.code = code;
            this.out = out;
        }
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);

        Window w = getWindow();
        w.addFlags(WindowManager.LayoutParams.FLAG_DRAWS_SYSTEM_BAR_BACKGROUNDS);
        w.setStatusBarColor(Color.parseColor("#0D1117"));
        w.setNavigationBarColor(Color.parseColor("#0D1117"));

        setContentView(buildUi());
        refreshStatus();
    }

    private int dp(int v) {
        return Math.round(TypedValue.applyDimension(
                TypedValue.COMPLEX_UNIT_DIP, v, getResources().getDisplayMetrics()));
    }

    private GradientDrawable roundedBg(int color, int radiusDp, int strokeColor, int strokeDp) {
        GradientDrawable d = new GradientDrawable();
        d.setColor(color);
        d.setCornerRadius(dp(radiusDp));
        if (strokeDp > 0) {
            d.setStroke(dp(strokeDp), strokeColor);
        }
        return d;
    }

    private TextView makeStatusLine(String initialText) {
        TextView tv = new TextView(this);
        tv.setText(initialText);
        tv.setTextColor(Color.parseColor("#C9D1D9"));
        tv.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13.5f);
        tv.setPadding(0, dp(5), 0, dp(5));
        return tv;
    }

    private View buildUi() {
        ScrollView scroll = new ScrollView(this);
        scroll.setBackgroundColor(Color.parseColor("#0D1117"));
        scroll.setFillViewport(true);

        LinearLayout outer = new LinearLayout(this);
        outer.setOrientation(LinearLayout.VERTICAL);
        outer.setGravity(Gravity.CENTER);
        outer.setPadding(dp(24), dp(32), dp(24), dp(32));

        LinearLayout card = new LinearLayout(this);
        card.setOrientation(LinearLayout.VERTICAL);
        card.setBackground(roundedBg(Color.parseColor("#161B22"), 24, Color.parseColor("#30363D"), 1));
        card.setPadding(dp(26), dp(26), dp(26), dp(26));
        LinearLayout.LayoutParams cardLp = new LinearLayout.LayoutParams(
                Math.min(getResources().getDisplayMetrics().widthPixels - dp(40), dp(540)),
                LinearLayout.LayoutParams.WRAP_CONTENT);
        card.setLayoutParams(cardLp);

        TextView title = new TextView(this);
        title.setText("OPPO Pad Mini 双系统切换 v2.0");
        title.setTextColor(Color.WHITE);
        title.setTextSize(TypedValue.COMPLEX_UNIT_SP, 22);
        title.setTypeface(Typeface.DEFAULT_BOLD);
        card.addView(title);

        TextView sub = new TextView(this);
        sub.setText("安全改写 SuperFb 默认启动项 + SHA-256 回读校验 + 零按键直进 macOS");
        sub.setTextColor(Color.parseColor("#8B949E"));
        sub.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13);
        sub.setPadding(0, dp(6), 0, dp(20));
        card.addView(sub);

        LinearLayout statusBox = new LinearLayout(this);
        statusBox.setOrientation(LinearLayout.VERTICAL);
        statusBox.setBackground(roundedBg(Color.parseColor("#0D1117"), 16, Color.parseColor("#21262D"), 1));
        statusBox.setPadding(dp(18), dp(14), dp(18), dp(14));

        tvRootStatus = makeStatusLine("⏳ KernelSU Root：检测中...");
        tvEfispStatus = makeStatusLine("⏳ efisp 引导分区：检测中...");
        tvEspStatus = makeStatusLine("⏳ macOS 双系统组件：检测中...");
        tvCurrentDefault = makeStatusLine("⏳ 当前开机默认项：读取中...");

        statusBox.addView(tvRootStatus);
        statusBox.addView(tvEfispStatus);
        statusBox.addView(tvEspStatus);
        statusBox.addView(tvCurrentDefault);
        card.addView(statusBox);

        btnSwitchMac = new Button(this);
        btnSwitchMac.setText("一键切换到 macOS 27.3");
        btnSwitchMac.setAllCaps(false);
        btnSwitchMac.setTextColor(Color.WHITE);
        btnSwitchMac.setTextSize(TypedValue.COMPLEX_UNIT_SP, 16);
        btnSwitchMac.setTypeface(Typeface.DEFAULT_BOLD);
        btnSwitchMac.setBackground(roundedBg(Color.parseColor("#238636"), 14, Color.parseColor("#2EA043"), 1));
        LinearLayout.LayoutParams btnLp = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, dp(52));
        btnLp.topMargin = dp(20);
        btnSwitchMac.setLayoutParams(btnLp);
        btnSwitchMac.setOnClickListener(v -> confirmSwitchToMac());
        card.addView(btnSwitchMac);

        btnSetAndroid = new Button(this);
        btnSetAndroid.setText("仅将开机默认设为安卓（不重启）");
        btnSetAndroid.setAllCaps(false);
        btnSetAndroid.setTextColor(Color.parseColor("#C9D1D9"));
        btnSetAndroid.setTextSize(TypedValue.COMPLEX_UNIT_SP, 14);
        btnSetAndroid.setBackground(roundedBg(Color.parseColor("#21262D"), 12, Color.parseColor("#30363D"), 1));
        LinearLayout.LayoutParams secLp = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, dp(46));
        secLp.topMargin = dp(12);
        btnSetAndroid.setLayoutParams(secLp);
        btnSetAndroid.setOnClickListener(v -> setDefaultAndroidOnly());
        card.addView(btnSetAndroid);

        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        LinearLayout.LayoutParams rowLp = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT);
        rowLp.topMargin = dp(10);
        row.setLayoutParams(rowLp);

        Button btnRefresh = new Button(this);
        btnRefresh.setText("刷新状态");
        btnRefresh.setAllCaps(false);
        btnRefresh.setTextColor(Color.parseColor("#8B949E"));
        btnRefresh.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13);
        btnRefresh.setBackground(roundedBg(Color.parseColor("#0D1117"), 10, Color.parseColor("#30363D"), 1));
        LinearLayout.LayoutParams half1 = new LinearLayout.LayoutParams(0, dp(42), 1f);
        half1.rightMargin = dp(6);
        btnRefresh.setLayoutParams(half1);
        btnRefresh.setOnClickListener(v -> refreshStatus());

        Button btnEntries = new Button(this);
        btnEntries.setText("查看启动菜单");
        btnEntries.setAllCaps(false);
        btnEntries.setTextColor(Color.parseColor("#8B949E"));
        btnEntries.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13);
        btnEntries.setBackground(roundedBg(Color.parseColor("#0D1117"), 10, Color.parseColor("#30363D"), 1));
        LinearLayout.LayoutParams half2 = new LinearLayout.LayoutParams(0, dp(42), 1f);
        half2.leftMargin = dp(6);
        btnEntries.setLayoutParams(half2);
        btnEntries.setOnClickListener(v -> showBootEntriesDialog());

        row.addView(btnRefresh);
        row.addView(btnEntries);
        card.addView(row);

        TextView tip = new TextView(this);
        tip.setText("说明：只改写 efisp 尾部 1 KiB 默认记录（不动 BDS.efi 本体，也不动其他分区），写入后强制回读 4096 B SHA-256 校验通过才重启。");
        tip.setTextColor(Color.parseColor("#6E7681"));
        tip.setTextSize(TypedValue.COMPLEX_UNIT_SP, 11.5f);
        tip.setPadding(0, dp(16), 0, 0);
        card.addView(tip);

        outer.addView(card);
        scroll.addView(outer);
        return scroll;
    }

    private ShellResult runSu(String cmd) {
        try {
            ProcessBuilder pb = new ProcessBuilder("su", "-c", cmd);
            pb.redirectErrorStream(true);
            java.lang.Process p = pb.start();
            StringBuilder sb = new StringBuilder();
            try (BufferedReader br = new BufferedReader(new InputStreamReader(p.getInputStream()))) {
                String line;
                while ((line = br.readLine()) != null) {
                    if (sb.length() > 0) sb.append('\n');
                    sb.append(line);
                }
            }
            int code = p.waitFor();
            return new ShellResult(code, sb.toString().trim());
        } catch (Exception e) {
            return new ShellResult(-1, e.getClass().getSimpleName() + ": " + e.getMessage());
        }
    }

    private byte[] readFileExact(File f, int expectedLen) throws Exception {
        if (!f.exists() || f.length() != expectedLen) {
            throw new IllegalStateException("File size mismatch: " + f.getName() + " len=" + f.length());
        }
        byte[] buf = new byte[expectedLen];
        try (FileInputStream fis = new FileInputStream(f)) {
            int off = 0;
            while (off < expectedLen) {
                int n = fis.read(buf, off, expectedLen - off);
                if (n <= 0) throw new IllegalStateException("Unexpected EOF reading " + f.getName());
                off += n;
            }
        }
        return buf;
    }

    private byte[] readEfispBlockViaSu(long skipBlocks, int byteCount, String tag) throws Exception {
        File tmp = new File(getCacheDir(), "stm_" + tag + ".bin");
        //noinspection ResultOfMethodCallIgnored
        tmp.delete();
        int uid = Process.myUid();
        String path = tmp.getAbsolutePath();
        String cmd = "dd if=" + EFISP_DEV + " bs=4096 skip=" + skipBlocks + " count=1 of='" + path
                + "' 2>/dev/null && chown " + uid + ":" + uid + " '" + path + "' && chmod 600 '" + path + "'";
        ShellResult r = runSu(cmd);
        if (r.code != 0) {
            //noinspection ResultOfMethodCallIgnored
            tmp.delete();
            throw new IllegalStateException("读取 efisp 失败(code=" + r.code + "): " + r.out);
        }
        try {
            return readFileExact(tmp, byteCount);
        } finally {
            //noinspection ResultOfMethodCallIgnored
            tmp.delete();
        }
    }

    private void writeSlot0Verified(String targetRecord) throws Exception {
        if (!hasRoot || !efispValid) {
            throw new IllegalStateException("环境未通过安全检查，拒绝写入 efisp");
        }
        long lastBlock = EfispStore.computeLastBlockIndex(efispSize);

        // 1. Re-verify MZ header at block 0 right before writing
        byte[] headBlock = readEfispBlockViaSu(0, EfispStore.BLOCK_SIZE, "head");
        if (!EfispStore.hasMzHeader(headBlock)) {
            throw new IllegalStateException("efisp 头部不是有效的 MZ/EFI 镜像，已中止写入！");
        }

        // 2. Read current last 4096-byte block (preserves [0..2047] and Slot 1 [3072..4095])
        byte[] origLast = readEfispBlockViaSu(lastBlock, EfispStore.BLOCK_SIZE, "last_orig");

        // 3. Build modified 4096-byte block in pure Java
        byte[] newLast = EfispStore.writeSlot0(origLast, targetRecord);
        String expectedSha = EfispStore.sha256Hex(newLast);

        // 4. Write newLast to app cache file
        File stage = new File(getCacheDir(), "stm_last_new.bin");
        try (FileOutputStream fos = new FileOutputStream(stage)) {
            fos.write(newLast);
            fos.getFD().sync();
        }

        try {
            String path = stage.getAbsolutePath();
            // 5. Verify staged file size & SHA-256 as root, write last block with conv=notrunc, sync, readback SHA-256
            String cmd = "set -e; "
                    + "SZ=$(stat -c %s '" + path + "'); "
                    + "SHA=$(sha256sum '" + path + "' | awk '{print $1}'); "
                    + "if [ \"$SZ\" != \"4096\" ] || [ \"$SHA\" != \"" + expectedSha + "\" ]; then "
                    + "  echo \"PRE_CHECK_FAIL:$SZ:$SHA\"; exit 2; "
                    + "fi; "
                    + "dd if='" + path + "' of=" + EFISP_DEV + " bs=4096 seek=" + lastBlock + " count=1 conv=notrunc 2>/dev/null; "
                    + "sync; "
                    + "RB=$(dd if=" + EFISP_DEV + " bs=4096 skip=" + lastBlock + " count=1 2>/dev/null | sha256sum | awk '{print $1}'); "
                    + "echo \"READBACK:$RB\"";
            ShellResult wr = runSu(cmd);
            if (wr.code != 0) {
                throw new IllegalStateException("写入 efisp 失败(code=" + wr.code + "): " + wr.out);
            }
            if (!wr.out.contains("READBACK:" + expectedSha)) {
                throw new IllegalStateException("回读校验不匹配！预期 " + expectedSha + "，实际 " + wr.out);
            }
        } finally {
            //noinspection ResultOfMethodCallIgnored
            stage.delete();
        }
    }

    private void refreshStatus() {
        setButtonsEnabled(false);
        executor.execute(() -> {
            ShellResult idRes = runSu("id");
            boolean rootOk = (idRes.code == 0 && idRes.out.contains("uid=0"));

            boolean efispOk = false;
            long sizeBytes = 0L;
            boolean macOk = false;
            String entriesText = "";
            String slot0 = "";
            String efispErr = "";

            if (rootOk) {
                try {
                    ShellResult szRes = runSu("blockdev --getsize64 " + EFISP_DEV);
                    if (szRes.code != 0) {
                        throw new IllegalStateException("blockdev 失败: " + szRes.out);
                    }
                    sizeBytes = Long.parseLong(szRes.out.trim());
                    long lastBlock = EfispStore.computeLastBlockIndex(sizeBytes);

                    byte[] headBlock = readEfispBlockViaSu(0, EfispStore.BLOCK_SIZE, "chk_head");
                    if (!EfispStore.hasMzHeader(headBlock)) {
                        throw new IllegalStateException("efisp 头部缺少 MZ 标记");
                    }

                    byte[] lastBlockBytes = readEfispBlockViaSu(lastBlock, EfispStore.BLOCK_SIZE, "chk_last");
                    slot0 = EfispStore.parseSlot0(lastBlockBytes);
                    efispOk = true;
                } catch (Exception e) {
                    efispErr = e.getMessage();
                }

                ShellResult macRes = runSu("test -b " + UNIXNU_ESP_DEV + " && test -s " + UNIXNU_EFI
                        + " && test -s " + ABL_NORMAL_EFI + " && echo OK");
                macOk = (macRes.code == 0 && macRes.out.contains("OK"));

                ShellResult catRes = runSu("cat " + BOOTENTRIES + " 2>/dev/null");
                entriesText = (catRes.code == 0) ? catRes.out : "";
            }

            final boolean fRoot = rootOk;
            final boolean fEfisp = efispOk;
            final long fSize = sizeBytes;
            final boolean fMac = macOk;
            final String fSlot0 = slot0;
            final String fEntries = entriesText;
            final String fErr = efispErr;

            mainHandler.post(() -> {
                hasRoot = fRoot;
                efispValid = fEfisp;
                efispSize = fSize;
                macReady = fMac;
                currentSlot0 = fSlot0;
                lastBootEntries = fEntries;

                if (fRoot) {
                    tvRootStatus.setText("✅ KernelSU Root：已授权");
                    tvRootStatus.setTextColor(Color.parseColor("#3FB950"));
                } else {
                    tvRootStatus.setText("❌ KernelSU Root：未授权（请在 KernelSU 中授予本应用超级用户权限）");
                    tvRootStatus.setTextColor(Color.parseColor("#F85149"));
                }

                if (!fRoot) {
                    tvEfispStatus.setText("⏳ efisp 引导分区：等待 Root 授权");
                    tvEfispStatus.setTextColor(Color.parseColor("#8B949E"));
                    tvEspStatus.setText("⏳ macOS 双系统组件：等待 Root 授权");
                    tvEspStatus.setTextColor(Color.parseColor("#8B949E"));
                    tvCurrentDefault.setText("⏳ 当前开机默认项：等待 Root 授权");
                    tvCurrentDefault.setTextColor(Color.parseColor("#8B949E"));
                } else {
                    if (fEfisp) {
                        tvEfispStatus.setText("✅ efisp 引导分区：正常（" + (fSize / 1024) + " KiB，MZ 头有效）");
                        tvEfispStatus.setTextColor(Color.parseColor("#3FB950"));
                    } else {
                        tvEfispStatus.setText("❌ efisp 异常：" + fErr);
                        tvEfispStatus.setTextColor(Color.parseColor("#F85149"));
                    }

                    if (fMac) {
                        tvEspStatus.setText("✅ macOS 双系统组件：p17 / UniXNU.efi / ABL_normal.efi 齐全");
                        tvEspStatus.setTextColor(Color.parseColor("#3FB950"));
                    } else {
                        tvEspStatus.setText("⚠️ macOS 双系统组件缺失（检查 p17 或 UniXNU.efi）");
                        tvEspStatus.setTextColor(Color.parseColor("#D29922"));
                    }

                    tvCurrentDefault.setText("📌 当前开机默认项：" + EfispStore.describeSlot0(fSlot0));
                    tvCurrentDefault.setTextColor(Color.parseColor("#58A6FF"));
                }

                setButtonsEnabled(true);
            });
        });
    }

    private void setButtonsEnabled(boolean enabled) {
        btnSwitchMac.setEnabled(enabled);
        btnSetAndroid.setEnabled(enabled);
    }

    private void confirmSwitchToMac() {
        if (!hasRoot) {
            Toast.makeText(this, "请先在 KernelSU 中授予本应用 Root 权限", Toast.LENGTH_LONG).show();
            refreshStatus();
            return;
        }
        if (!efispValid || !macReady) {
            new AlertDialog.Builder(this)
                    .setTitle("安全检查未通过")
                    .setMessage("检测到 efisp 分区或 macOS 双系统文件未就绪，已拒绝写入以保护系统。")
                    .setPositiveButton("确定", null)
                    .show();
            return;
        }
        new AlertDialog.Builder(this)
                .setTitle("一键切换到 macOS 27.3")
                .setMessage("即将把开机默认项安全写入为 macOS 27.3，完成 4096 B SHA-256 回读校验后自动重启直进 macOS。\n\n全程无需按任何按键，确认继续吗？")
                .setPositiveButton("立即切换", (d, w) -> doSwitchToMac())
                .setNegativeButton("取消", null)
                .show();
    }

    private void doSwitchToMac() {
        setButtonsEnabled(false);
        btnSwitchMac.setText("正在写入默认项并校验...");
        executor.execute(() -> {
            try {
                writeSlot0Verified(EfispStore.RECORD_MACOS);
                mainHandler.post(() -> btnSwitchMac.setText("校验 100% 通过，正在重启进入 macOS..."));
                ShellResult rb = runSu("sync; svc power reboot || reboot");
                if (rb.code != 0) {
                    throw new IllegalStateException("默认项已写入成功，但触发重启失败: " + rb.out);
                }
            } catch (Exception e) {
                mainHandler.post(() -> {
                    btnSwitchMac.setText("一键切换到 macOS 27.3");
                    setButtonsEnabled(true);
                    new AlertDialog.Builder(this)
                            .setTitle("切换已中止")
                            .setMessage(e.getMessage())
                            .setPositiveButton("确定", null)
                            .show();
                    refreshStatus();
                });
            }
        });
    }

    private void setDefaultAndroidOnly() {
        if (!hasRoot || !efispValid) {
            Toast.makeText(this, "Root 或 efisp 校验未就绪", Toast.LENGTH_SHORT).show();
            refreshStatus();
            return;
        }
        setButtonsEnabled(false);
        btnSetAndroid.setText("正在写入并回读校验...");
        executor.execute(() -> {
            try {
                writeSlot0Verified(EfispStore.RECORD_ANDROID);
                mainHandler.post(() -> {
                    btnSetAndroid.setText("仅将开机默认设为安卓（不重启）");
                    Toast.makeText(this, "✅ 已将默认项设为原厂安卓（SHA-256 回读校验通过）", Toast.LENGTH_LONG).show();
                    refreshStatus();
                });
            } catch (Exception e) {
                mainHandler.post(() -> {
                    btnSetAndroid.setText("仅将开机默认设为安卓（不重启）");
                    setButtonsEnabled(true);
                    new AlertDialog.Builder(this)
                            .setTitle("写入失败")
                            .setMessage(e.getMessage())
                            .setPositiveButton("确定", null)
                            .show();
                });
            }
        });
    }

    private void showBootEntriesDialog() {
        String msg = hasRoot
                ? (lastBootEntries.isEmpty() ? "(空)" : lastBootEntries)
                : "请先在 KernelSU 中授予本应用超级用户权限。";
        new AlertDialog.Builder(this)
                .setTitle(BOOTENTRIES)
                .setMessage(msg)
                .setPositiveButton("关闭", null)
                .show();
    }
}
