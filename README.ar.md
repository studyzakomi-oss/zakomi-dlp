# zakomi-dlp — واجهة سهلة في الطرفية لـ yt-dlp، مرتّبة لـ Jellyfin

**[English](README.md)** · **[كل الأوامر والاختصارات](docs/USAGE.ar.md)**

يسألك `zakomi-dlp` (الأمر: **`zd`**) أسئلة بسيطة (ماذا، أي جودة، أين يُحفظ)، ثم يترك [**yt-dlp**](https://github.com/yt-dlp/yt-dlp)
يقوم بالتنزيل في الخلفية، ويرتّب كل شيء كما يتوقعه [Jellyfin](https://jellyfin.org): مجلد لكل فيلم أو مسلسل
أو قناة أو قائمة، وملفات `.nfo`، وصور، وترجمة EN/AR، ونص مكتوب `.md` عند الطلب.

يعمل على **لينكس** و**أندرويد** (Termux) و**ويندوز** (WSL).

<p align="center"><img src="docs/menu.svg" alt="قائمة zakomi-dlp" width="560"></p>

> zd **ليس** أداة تنزيل بحد ذاته، و**لا يتبع** مشروع yt-dlp ولا يوتيوب ولا Jellyfin.
> كل التنزيل ودعم المواقع ومعالجة الوسائط يقوم به yt-dlp و FFmpeg. انظر [الشكر](#الشكر) و[الجانب القانوني](#الجانب-القانوني).

## المزايا
- **قائمة تفاعلية**: الصق رابطًا أو أكثر، مع سؤال «نفس الإعدادات لكل الروابط؟».
- **اختيار الملفات المرافقة**: تعليمي أو ترفيهي (مقترحان)، أو قائمة Custom: ترجمة EN/AR، صورة، `.nfo`، وصف، نص `.md` بتوقيتات. يُحفظ الاختيار لكل قائمة/قناة.
- **خفيف على السيرفر الصغير**: الأخف حجمًا أولًا، وأقل أولوية للمعالج والقرص حتى يبقى Jellyfin سلسًا.
- **ترتيب Jellyfin**: Movies، وShows (`S01E001`)، وYouTube/TikTok/Videos، وMusic، ومسار مخصص؛
  كل قائمة تشغيل في مجلد باسمها ومرقّمة بترتيبها.
- **طابور في الخلفية**: خدمة مستخدم `zd-worker` تكمل بعد انقطاع SSH وبعد إعادة التشغيل، وتستأنف الملف الناقص.
  المهمة الفاشلة يُعاد تجريبها لاحقًا (3 مرات) ويكمل الطابور. **لا** جدول تلقائي: يُنزَّل فقط ما أضفته أنت.
- **قوائم وقنوات محفوظة**: `zd update` يأخذ الجديد فقط.
- **متابعة قناة «من الآن»**: الجديد فقط، ويتوقف عند أول فيديو أقدم بدل فحص القناة كلها.
- **H.264 أولًا ولا شيء أعلى من 1080p60**، ليعمل مباشرة على التلفاز والهاتف.
- ملف C واحد بلا مكتبات إضافية.

## التثبيت

### لينكس (Debian / Ubuntu)
```bash
sudo apt install build-essential ffmpeg git
sudo curl -L https://github.com/yt-dlp/yt-dlp/releases/latest/download/yt-dlp -o /usr/local/bin/yt-dlp
sudo chmod a+rx /usr/local/bin/yt-dlp
curl -fsSL https://deno.land/install.sh | sh        # يحتاجه yt-dlp مع يوتيوب

git clone https://github.com/studyzakomi-oss/zakomi-dlp && cd zakomi-dlp
make && sudo make install        # /usr/local/bin/zd (و zakomi-dlp) و /etc/zd.conf
make install-user                # خدمة التنزيل في الخلفية (بلا root)
sudo loginctl enable-linger "$USER"   # اختياري: تعمل الخدمة دون تسجيل دخول
zd init
```

### أندرويد (Termux)
ثبّت [Termux](https://termux.dev) من F-Droid أو GitHub (ليس نسخة متجر Play القديمة)، ثم:
```bash
pkg update && pkg install clang make git ffmpeg python nodejs
pip install -U "yt-dlp[default]"
termux-setup-storage                     # السماح بالوصول إلى ذاكرة الهاتف

git clone https://github.com/studyzakomi-oss/zakomi-dlp && cd zakomi-dlp
make && make install                     # بلا sudo في Termux
mkdir -p ~/.config/zd && echo "MEDIA_ROOT=$HOME/storage/shared/Media" > ~/.config/zd/zd.conf
zd init
```
لا يوجد systemd في أندرويد، فيعمل العامل كعملية في الخلفية (السجل: `zd log`).
شغّل `termux-wake-lock` قبل التنزيلات الطويلة حتى لا يُنيم أندرويد تطبيق Termux.
يستعمل zd برنامج Node.js تلقائيًا إذا لم يوجد Deno.

### ويندوز (10 / 11) عبر WSL
في PowerShell (كمسؤول): `wsl --install`، ثم أعد التشغيل، وافتح **Ubuntu** من قائمة ابدأ،
واتبع خطوات **لينكس** أعلاه. للحفظ في مجلد ويندوز ضع مثلًا `MEDIA_ROOT=/mnt/d/Media` في `/etc/zd.conf`.
إذا لم يكن systemd مفعّلًا في WSL، يشغّل zd العامل كعملية في الخلفية تلقائيًا (كما في أندرويد).

## الأوامر
اكتب **`zd`** للقائمة، أو انظر **[docs/USAGE.ar.md](docs/USAGE.ar.md)** لكل الأوامر والخيارات والملفات.

| أمر | الوظيفة |
|---|---|
| `zd` | القائمة التفاعلية |
| `zd <رابط>` | نفس الأسئلة لرابط واحد |
| `zd <اسم> update` / `zd update` | الجديد فقط من قائمة/قناة محفوظة أو من الكل |
| `zd status` / `zd log` / `zd stop` / `zd start` | الحالة / السجل (q للإغلاق) / إيقاف / تشغيل العامل |
| `zd kill` | إغلاق نوافذ السجل وإيقاف التنزيل فورًا |
| `zd retry` / `zd cancel <n>` | إعادة الفاشل / حذف مهمة من الطابور |
| `zd follow <روابط أو ملف>` | متابعة قنوات ابتداءً من أحدث فيديو |

## إذا طلب الموقع تسجيل الدخول أو «confirm you're not a bot»
صدّر ملف cookies من المتصفح بصيغة Netscape (إضافة «Get cookies.txt LOCALLY»، ويُفضَّل حساب ثانوي)
وضعه في `~/.config/zd/cookies.txt` ثم `chmod 600`. لا تشاركه مع أحد: يعطي صلاحية على الحساب.

## الشكر
- **[yt-dlp](https://github.com/yt-dlp/yt-dlp)**: يقوم بكل التنزيل. zd يبني أوامر yt-dlp ويشغّله فقط،
  ولا يحتوي أي جزء من كوده. رخصة yt-dlp هي [The Unlicense](https://github.com/yt-dlp/yt-dlp/blob/master/LICENSE).
  فكرة الواجهة السهلة مستوحاة من مجتمع yt-dlp ومن يبنون عليه — شكرًا لهم.
- **[FFmpeg](https://ffmpeg.org)** (LGPL/GPL): الدمج والتحويل والصور والترجمة، يُستدعى كبرنامج.
- **[Deno](https://deno.com)** و**[Node.js](https://nodejs.org)** (MIT): يستعملهما yt-dlp مع يوتيوب.
- **[Jellyfin](https://jellyfin.org)** (GPL): zd يتبع طريقة تسميته وملفات NFO، ولا يحتويه ولا يستدعيه.

## الجانب القانوني
- zakomi-dlp مرخّص بـ [رخصة MIT](LICENSE).
- zakomi-dlp لا يتجاوز أي حماية DRM أو حماية نسخ.
- **أنت مسؤول عمّا تنزّله**: نزّل فقط ما تملكه أو ما رخصته حرة أو ما لديك إذن بتنزيله،
  واحترم شروط استخدام المواقع وقوانين حقوق النشر في بلدك.
- YouTube وTikTok وJellyfin وغيرها علامات تجارية لأصحابها، وzakomi-dlp لا يتبع أيًّا منها.
