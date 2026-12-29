#!/data/user/0/ai.antigem/files/usr/bin/bash
set -euo pipefail

PROJ="/storage/emulated/0/Download/SmartPhoneMini-Live/RideHUD_Android"
OUT_APK="/storage/emulated/0/Download/RideHUD-SmartPhoneMini.apk"
REPO_APK="/storage/emulated/0/Download/SmartPhoneMini-Live/RideHUD_App/RideHUD-SmartPhoneMini.apk"
ANDROID_JAR="$TMPDIR/android_sdk/android.jar"
WORK="$TMPDIR/ridehud_apk_build"

rm -rf "$WORK" && mkdir -p "$WORK/res/mipmap-xxhdpi" "$WORK/gen" "$WORK/obj" "$WORK/dex"

# 1. Generate clean 144x144 launcher icon PNG (dark navy rounded badge + cyan navigation arrow)
node -e '
const fs = require("fs"), zlib = require("zlib");
const W = 144, H = 144;
function crc32(b){let c=0xffffffff;for(let i=0;i<b.length;i++){c^=b[i];for(let k=0;k<8;k++)c=(c>>>1)^(0xedb88320&-(c&1));}return(c^0xffffffff)>>>0;}
function chunk(t,d){const b=Buffer.alloc(12+d.length);b.writeUInt32BE(d.length,0);b.write(t,4,4,"ascii");d.copy(b,8);b.writeUInt32BE(crc32(b.subarray(4,8+d.length)),8+d.length);return b;}
const raw = Buffer.alloc((W * 4 + 1) * H);
for (let y = 0; y < H; y++) {
  const ro = y * (W * 4 + 1); raw[ro] = 0;
  for (let x = 0; x < W; x++) {
    const cx = x - W/2, cy = y - H/2, r = Math.hypot(cx, cy);
    let R=10, G=24, B=48, A=255;
    // Rounded square mask
    const rx = Math.max(Math.abs(cx) - 42, 0), ry = Math.max(Math.abs(cy) - 42, 0);
    const d = Math.hypot(rx, ry);
    if (d > 26) { A = 0; }
    else {
      // Gradient bg
      R = Math.round(8 + (y/H)*14); G = Math.round(28 + (x/W)*45); B = Math.round(68 + (x/W)*95);
      // Outer cyan ring
      if (r < 52 && r > 44) { R = 0; G = 225; B = 185; }
      // Navigation arrow pointing up-right
      const ax = (x - 72), ay = (y - 72);
      // Tip (0,-36), Left (-28,28), Center (0,12), Right (28,28)
      const inTri = (px,py,x1,y1,x2,y2,x3,y3) => {
        const s1=(x2-x1)*(py-y1)-(y2-y1)*(px-x1);
        const s2=(x3-x2)*(py-y2)-(y3-y2)*(px-x2);
        const s3=(x1-x3)*(py-y3)-(y1-y3)*(px-x3);
        return (s1>=0&&s2>=0&&s3>=0)||(s1<=0&&s2<=0&&s3<=0);
      };
      if (inTri(ax,ay, 0,-36, -26,26, 0,10)) { R=110; G=240; B=255; }
      else if (inTri(ax,ay, 0,-36, 0,10, 26,26)) { R=255; G=255; B=255; }
    }
    raw[ro+1+x*4]=R; raw[ro+1+x*4+1]=G; raw[ro+1+x*4+2]=B; raw[ro+1+x*4+3]=A;
  }
}
const ih=Buffer.alloc(13); ih.writeUInt32BE(W,0); ih.writeUInt32BE(H,4); ih[8]=8; ih[9]=6;
fs.writeFileSync(process.argv[1], Buffer.concat([Buffer.from([137,80,78,71,13,10,26,10]), chunk("IHDR",ih), chunk("IDAT",zlib.deflateSync(raw)), chunk("IEND",Buffer.alloc(0))]));
' "$WORK/res/mipmap-xxhdpi/ic_launcher.png"

# 2. Compile resources with aapt2
aapt2 compile --dir "$WORK/res" -o "$WORK/res.zip"
aapt2 link \
  -I "$ANDROID_JAR" \
  --manifest "$PROJ/AndroidManifest.xml" \
  -A "$PROJ/assets" \
  -o "$WORK/unaligned.apk" \
  --java "$WORK/gen" \
  "$WORK/res.zip"

# 3. Compile Java sources (target Java 11 bytecode for d8 compatibility)
javac -source 11 -target 11 \
  -classpath "$ANDROID_JAR" \
  -d "$WORK/obj" \
  "$WORK/gen/com/smartphonemini/ridehud/R.java" \
  "$PROJ/src/com/smartphonemini/ridehud/"*.java

# 4. Convert .class -> classes.dex with d8
d8 --min-api 26 --lib "$ANDROID_JAR" --output "$WORK/dex" $(find "$WORK/obj" -name "*.class")

# 5. Add classes.dex into APK
cp "$WORK/dex/classes.dex" "$WORK/classes.dex"
(cd "$WORK" && jar uf unaligned.apk classes.dex)

# 6. Align APK with zipalign
zipalign -f -p 4 "$WORK/unaligned.apk" "$WORK/aligned.apk"

# 7. Create/reuse signing keystore and sign with apksigner (V1 + V2 + V3)
KS="$TMPDIR/android_sdk/ridehud_release.jks"
if [ ! -f "$KS" ]; then
  keytool -genkeypair -v -keystore "$KS" -storepass smartphonemini -keypass smartphonemini \
    -alias ridehud -keyalg RSA -keysize 2048 -validity 10000 \
    -dname "CN=SmartPhoneMini RideHUD, O=SmartPhoneMini, C=VN"
fi

apksigner sign --ks "$KS" --ks-pass pass:smartphonemini --key-pass pass:smartphonemini \
  --out "$WORK/signed.apk" "$WORK/aligned.apk"

apksigner verify --verbose "$WORK/signed.apk"
cp "$WORK/signed.apk" "$OUT_APK"
cp "$WORK/signed.apk" "$REPO_APK"
ls -lh "$OUT_APK" "$REPO_APK"
echo "APK_BUILD_VERIFIED_OK"
