#!/usr/bin/env python3
"""Prints documents whose text is known, for bench/text.py --corpus.

    python bench/make_corpus.py <out folder> [--chromium <program>]

Every document is a pair <category>/<name>.pdf and <name>.txt. The text file holds what
was typed, in the order it is read, so a tool is scored against the source and not
against another tool. The words are our own, apart from articles of the Universal
Declaration of Human Rights, which is in the public domain.

Three programs print them, since each writes text into a PDF in its own way: Chromium
(browsers and most web applications), LaTeX (papers) and reportlab (invoices and reports
from Python). A program that is missing is skipped, with a message. The scripts need the
Noto fonts (Ubuntu: fonts-noto-core fonts-noto-cjk) and python packages reportlab, pypdf.
"""

import argparse
import html
import pathlib
import re
import shutil
import subprocess
import tempfile
import textwrap

PROSE = """
The harbour town had two clocks, and they had never agreed. The one on the customs house ran four minutes fast, because the first harbour master wanted the clerks at their desks before the tide turned. The one on the church ran slow, for reasons that nobody could remember and everybody could explain.
Travellers noticed this at once and residents not at all. A resident would say that the ferry left at nine by the customs house, or that supper was at seven by the church, and the listener would know exactly what was meant without doing any arithmetic.
When the railway came, the company sent an engineer to put the matter right. He carried a chronometer in a padded box, and he set both clocks to the same minute on a bright morning in April. For eleven days the town was late for everything.
On the twelfth day the clocks were found to have returned to their old habits. The engineer wrote a careful report, in which he blamed the salt air, the pigeons and the quality of the local oil, and he left on the evening train, which he missed by four minutes.
Measurements of this kind are easy to make and hard to interpret. A difference that is constant can be corrected; a difference that grows can at least be predicted. The clocks did neither, for their error depended on who was looking at them and why.
The museum keeps the chronometer in a glass case by the stairs. Its label says that the instrument is accurate to one second in a month, and a second label, in a different hand, adds that accuracy was never the difficulty.
Several authors have since argued that a town with two clocks is better informed than a town with one. With one clock you know the time, or believe that you do. With two you know something about the clocks as well, and you are reminded to ask.
""".strip().split("\n")

NOTES = """
The figures cover the calendar year and are given in thousands unless a line says otherwise. Amounts for the year before were restated after the sale of the northern branch.
Revenue rose because more visitors came in the spring, and costs rose because the roof could not wait any longer. The board expects neither to happen again next year.
Reserves stand at a level that the auditors describe as prudent, which is the word they use when they would have liked a little more.
""".strip().split("\n")

LANGUAGES = {
    "arabic": ("ar", "Noto Naskh Arabic", """
الإعلان العالمي لحقوق الإنسان
يولد جميع الناس أحرارا متساوين في الكرامة والحقوق، وقد وهبوا عقلا وضميرا وعليهم أن يعامل بعضهم بعضا بروح الإخاء.
لكل إنسان حق التمتع بكافة الحقوق والحريات الواردة في هذا الإعلان، دون أي تمييز، كالتمييز بسبب العنصر أو اللون أو الجنس أو اللغة أو الدين أو الرأي السياسي أو أي رأي آخر.
لكل فرد الحق في الحياة والحرية وسلامة شخصه.
لا يجوز استرقاق أو استعباد أي شخص، ويحظر الاسترقاق وتجارة الرقيق بكافة أوضاعهما."""),
    "arabic-mixed": ("ar", "Noto Naskh Arabic", """
تقرير المبيعات لعام 2025
بلغت الإيرادات 1,250 ألف دولار في الربع الأول، أي بزيادة 12.5% عن عام 2024.
يستخدم الفريق برنامج DuckDB لقراءة ملفات PDF وتحويلها إلى جداول (انظر الصفحة 14).
اتصل بنا على الرقم +966 11 555 0123 أو عبر البريد info@example.com قبل 31/12/2025.
النسخة الثالثة من Open Source Guide متاحة الآن في المكتبة."""),
    "hebrew": ("he", "Noto Sans Hebrew", """
ההכרזה לכל באי עולם בדבר זכויות האדם
כל בני האדם נולדו בני חורין ושווים בערכם ובזכויותיהם. כולם חוננו בתבונה ובמצפון, לפיכך חובה עליהם לנהוג איש ברעהו ברוח של אחווה.
כל אדם זכאי לזכויות ולחרויות שנקבעו בהכרזה זו ללא הפליה כלשהי מטעמי גזע, צבע, מין, לשון, דת, דעה פוליטית או דעה בבעיות אחרות.
כל אדם יש לו הזכות לחיים, לחרות ולבטחון אישי.
לא יהיה אדם עבד או משועבד; עבדות וסחר עבדים ייאסרו לכל צורותיהם."""),
    "hebrew-mixed": ("he", "Noto Sans Hebrew", """
חשבונית מספר 4711
סך הכול לתשלום: 1,284.50 ש"ח עד 15.03.2026, כולל מע"מ בשיעור 18%.
החברה Example Systems Ltd תספק 25 יחידות של דגם X200 (לבן) בתוך 10 ימים.
לשאלות אפשר לכתוב אל billing@example.com או להתקשר 03-555-0199.
המסמך נוצר בעזרת DuckDB גרסה 2.0 ביום ראשון."""),
    "persian": ("fa", "Noto Naskh Arabic", """
اعلامیه جهانی حقوق بشر
تمام افراد بشر آزاد زاده می‌شوند و از لحاظ حیثیت و کرامت و حقوق با هم برابرند. همگی دارای عقل و وجدان هستند و باید با یکدیگر با روحیه‌ای برادرانه رفتار کنند.
هر کس می‌تواند بی هیچ گونه تمایزی از تمام حقوق و آزادی‌هایی که در این اعلامیه ذکر شده است بهره‌مند گردد.
هر فردی حق زندگی، آزادی و امنیت شخصی دارد. جمعیت شهر در سال ۱۴۰۳ حدود ۲۵۰ هزار نفر بود."""),
    "urdu": ("ur", "Noto Naskh Arabic", """
انسانی حقوق کا عالمی منشور
تمام انسان آزاد اور حقوق و عزت کے اعتبار سے برابر پیدا ہوئے ہیں۔ انہیں ضمیر اور عقل ودیعت ہوئی ہے۔ اس لیے انہیں ایک دوسرے کے ساتھ بھائی چارے کا سلوک کرنا چاہیے۔
ہر شخص کو اپنی جان، آزادی اور ذاتی تحفظ کا حق ہے۔
کوئی شخص غلام یا لونڈی بنا کر نہ رکھا جا سکے گا۔ غلامی اور بردہ فروشی، چاہے اس کی کوئی شکل بھی ہو، ممنوع قرار دی جائے گی۔"""),
    "chinese-simplified": ("zh-CN", "Noto Sans CJK SC", """
世界人权宣言
人人生而自由，在尊严和权利上一律平等。他们赋有理性和良心，并应以兄弟关系的精神相对待。
人人有资格享有本宣言所载的一切权利和自由，不分种族、肤色、性别、语言、宗教、政治或其他见解、国籍或社会出身、财产、出生或其他身分等任何区别。
人人有权享有生命、自由和人身安全。任何人不得使为奴隶或奴役；一切形式的奴隶制度和奴隶买卖，均应予以禁止。
2025年第三季度，公司使用DuckDB处理了约1200万条记录，比上一年增长35%。"""),
    "chinese-traditional": ("zh-TW", "Noto Sans CJK TC", """
世界人權宣言
人人生而自由，在尊嚴和權利上一律平等。他們賦有理性和良心，並應以兄弟關係的精神相對待。
人人有資格享有本宣言所載的一切權利和自由，不分種族、膚色、性別、語言、宗教、政治或其他見解、國籍或社會出身、財產、出生或其他身分等任何區別。
人人有權享有生命、自由和人身安全。任何人不得使為奴隸或奴役；一切形式的奴隸制度和奴隸買賣，均應予以禁止。"""),
    "japanese": ("ja", "Noto Sans CJK JP", """
世界人権宣言
すべての人間は、生れながらにして自由であり、かつ、尊厳と権利とについて平等である。人間は、理性と良心とを授けられており、互いに同胞の精神をもって行動しなければならない。
すべて人は、人種、皮膚の色、性、言語、宗教、政治上その他の意見、国民的若しくは社会的出身、財産、門地その他の地位又はこれに類するいかなる事由による差別をも受けることなく、この宣言に掲げるすべての権利と自由とを享有することができる。
すべて人は、生命、自由及び身体の安全に対する権利を有する。会議は10月3日（金）の午後2時からオンラインで行います。"""),
    "korean": ("ko", "Noto Sans CJK KR", """
세계 인권 선언
모든 인간은 태어날 때부터 자유로우며 그 존엄과 권리에 있어 동등하다. 인간은 천부적으로 이성과 양심을 부여받았으며 서로 형제애의 정신으로 행동하여야 한다.
모든 사람은 인종, 피부색, 성, 언어, 종교, 정치적 또는 기타의 견해, 민족적 또는 사회적 출신, 재산, 출생 또는 기타의 신분과 같은 어떠한 종류의 차별이 없이, 이 선언에 규정된 모든 권리와 자유를 향유할 자격이 있다.
모든 사람은 생명과 신체의 자유와 안전에 대한 권리를 가진다. 2025년 3분기 매출은 1,240억 원이다."""),
    "thai": ("th", "Noto Sans Thai", """
ปฏิญญาสากลว่าด้วยสิทธิมนุษยชน
มนุษย์ทั้งหลายเกิดมามีอิสระและเสมอภาคกันในเกียรติศักดิ์และสิทธิ ต่างมีเหตุผลและมโนธรรม และควรปฏิบัติต่อกันด้วยเจตนารมณ์แห่งภราดรภาพ
ทุกคนย่อมมีสิทธิและอิสรภาพทั้งปวงตามที่กำหนดไว้ในปฏิญญานี้ โดยปราศจากความแตกต่างไม่ว่าชนิดใด ๆ
คนทุกคนมีสิทธิในการดำรงชีวิต เสรีภาพ และความมั่นคงแห่งตัวตน"""),
    "hindi": ("hi", "Noto Sans Devanagari", """
मानव अधिकारों की सार्वभौम घोषणा
सभी मनुष्यों को गौरव और अधिकारों के मामले में जन्मजात स्वतन्त्रता और समानता प्राप्त है। उन्हें बुद्धि और अन्तरात्मा की देन प्राप्त है और परस्पर उन्हें भाईचारे के भाव से बर्ताव करना चाहिए।
प्रत्येक व्यक्ति को जीवन, स्वाधीनता और वैयक्तिक सुरक्षा का अधिकार है।
कोई भी ग़ुलामी या दासता की हालत में न रखा जाएगा, ग़ुलामी-प्रथा और ग़ुलामों का व्यापार अपने सभी रूपों में निषिद्ध होगा।"""),
    "russian": ("ru", "Noto Serif", """
Всеобщая декларация прав человека
Все люди рождаются свободными и равными в своём достоинстве и правах. Они наделены разумом и совестью и должны поступать в отношении друг друга в духе братства.
Каждый человек должен обладать всеми правами и всеми свободами, провозглашёнными настоящей Декларацией, без какого бы то ни было различия.
Каждый человек имеет право на жизнь, на свободу и на личную неприкосновенность."""),
    "greek": ("el", "Noto Serif", """
Οικουμενική Διακήρυξη για τα Ανθρώπινα Δικαιώματα
Όλοι οι άνθρωποι γεννιούνται ελεύθεροι και ίσοι στην αξιοπρέπεια και τα δικαιώματα. Είναι προικισμένοι με λογική και συνείδηση, και οφείλουν να συμπεριφέρονται μεταξύ τους με πνεύμα αδελφοσύνης.
Κάθε άτομο έχει δικαίωμα στη ζωή, την ελευθερία και την προσωπική του ασφάλεια."""),
    "vietnamese": ("vi", "Noto Serif", """
Tuyên ngôn quốc tế về nhân quyền
Tất cả mọi người sinh ra đều được tự do và bình đẳng về nhân phẩm và quyền. Mọi con người đều được tạo hoá ban cho lý trí và lương tâm và cần phải đối xử với nhau trong tình bằng hữu.
Mọi người đều có quyền sống, quyền tự do và an toàn cá nhân. Không ai bị bắt làm nô lệ hoặc bị cưỡng bức làm việc như nô lệ."""),
    "polish-czech": ("pl", "Liberation Serif", """
Powszechna deklaracja praw człowieka
Wszyscy ludzie rodzą się wolni i równi pod względem swej godności i swych praw. Są oni obdarzeni rozumem i sumieniem i powinni postępować wobec innych w duchu braterstwa.
Všichni lidé rodí se svobodní a sobě rovní co do důstojnosti a práv. Jsou nadáni rozumem a svědomím a mají spolu jednat v duchu bratrství.
Každý má právo na život, svobodu a osobní bezpečnost. Zażółć gęślą jaźń. Příliš žluťoučký kůň úpěl ďábelské ódy."""),
}

PAGE = "body{font:11pt/1.4 'Liberation Serif';margin:0}h1{font-size:17pt}h2{font-size:13pt}@page{size:A4;margin:20mm}"


def paragraphs(lines, tag="p"):
    return "".join(f"<{tag}>{html.escape(line)}</{tag}>" for line in lines)


def language_page(name, css=""):
    lang, font, text = LANGUAGES[name]
    title, *rest = text.strip().split("\n")
    direction = "rtl" if lang in ("ar", "he", "fa", "ur") else "ltr"
    style = f"{PAGE} body{{font-family:'{font}';font-size:12pt;line-height:1.7}}{css}"
    return f"<html lang={lang} dir={direction}><style>{style}</style><h1>{title}</h1>{paragraphs(rest)}"


def soft_hyphenated(line):
    """Marks places to break, as a word processor with hyphenation has them."""
    return re.sub(r"\b\w{7,}\b", lambda m: "\u00ad".join(re.findall(r"\w{2}\w*?[aeiou](?=\w{3})|\w+", m[0])), line)


def rows(cells, tag="td"):
    return "".join("<tr>" + "".join(f"<{tag}>{c}</{tag}>" for c in row) + "</tr>" for row in cells)


def chromium_documents():
    en = f"<html lang=en><style>{PAGE}"
    yield "latin", "plain", f"{en}</style><h1>The two clocks</h1>{paragraphs(PROSE)}"
    yield "latin", "justified", f"{en} p{{text-align:justify;margin:0;text-indent:1.5em}}</style>{paragraphs(PROSE)}"
    yield "latin", "sans-ligatures", (
        f"{en} body{{font-family:'DejaVu Sans',sans-serif;font-variant-ligatures:common-ligatures}}</style>"
        + paragraphs(["The efficient officer filed five difficult offers in the affluent office.", *PROSE[:3]])
        + "<p style=\"font-family:'Carlito'\">A baffling waffle iron: the traffic officer first fixed the final office staff shuffle, after which the shifting afflictions of the fjord gift shop fitted fine.</p>"
    )
    yield "latin", "small-type", f"{en} body{{font-size:6.5pt}}</style>{paragraphs(PROSE)}"
    yield "latin", "tight-lines", f"{en} body{{line-height:.95}}p{{margin:0}}</style>{paragraphs(PROSE)}"
    yield "latin", "accents", (
        f"{en} body{{font-family:'Noto Serif'}}</style>"
        "<p>Façade, naïve, œuvre, Ærøskøbing, Łódź, Đakovo, straße, señor, coöperate, Århus, İstanbul, ğ, ș and ț.</p>"
        "<p>Le cœur a ses raisons que la raison ne connaît point : « on le sait en mille choses ».</p>"
        "<p>Der größte Käfer hieß Ägidius und fraß süße Äpfel über der Mündung der Oder.</p>"
        "<p>Prices: 12 €, £3.50, ¥400, 5 ¢; 3 × 4 ≠ 13, −7 °C, ½ cup, 10 µm, §4, “quoted”, ‘single’ – and — dashes…</p>"
    )
    yield "typography", "letterspaced", (
        f"{en} h1{{letter-spacing:.3em}}h2{{letter-spacing:.18em}}p.w{{letter-spacing:.08em}}</style>"
        f"<h1>ANNUAL REPORT</h1><h2>The two clocks of the harbour</h2>{paragraphs(PROSE[:2]).replace('<p>', '<p class=w>')}"
        f"<h2>What the engineer found</h2>{paragraphs(PROSE[2:4])}"
    )
    yield "typography", "drop-cap", (
        f"{en} p.d::first-letter{{font-size:44pt;float:left;line-height:.8;padding-right:3pt}}</style>"
        f"<h1>The two clocks</h1><p class=d>{PROSE[0]}</p>{paragraphs(PROSE[1:3])}<p class=d>{PROSE[3]}</p>"
    )
    yield "typography", "hyphenated", (
        f"{en} div{{columns:2;column-gap:8mm;text-align:justify;hyphens:manual}}p{{margin:0 0 4pt}}</style>"
        f"<div>{paragraphs([soft_hyphenated(p) for p in PROSE + PROSE[:4]])}</div>"
    )
    yield "typography", "superscripts", (
        f"{en} sup,sub{{font-size:65%}}</style><p>Water is H<sub>2</sub>O and the area is 40 m<sup>2</sup>, as the 19<sup>th</sup> survey said.<sup>1</sup> "
        f"{PROSE[4]}<sup>2</sup></p>{paragraphs(PROSE[5:])}<p><sup>1</sup> Harbour archive, box 7.</p><p><sup>2</sup> Museum notes.</p>"
    )
    yield "typography", "line-numbers", (
        f"{en} p{{margin:0 0 0 14mm;white-space:pre}}p i{{display:inline-block;width:10mm;margin-left:-14mm;font:8pt 'Liberation Sans'}}</style>"
        + "".join(f"<p><i>{n}</i>{line}</p>" for n, line in enumerate(textwrap.wrap(" ".join(PROSE), 80), 1))
    )
    two = "div.c{columns:2;column-gap:7mm;text-align:justify}p{margin:0 0 5pt}"
    yield "columns", "two", f"{en}{two}</style><h1>On towns with two clocks</h1><div class=c>{paragraphs(PROSE * 2)}</div>"
    yield "columns", "three", (
        f"{en}{two} div.c{{columns:3;column-gap:6mm;font-size:9.5pt}}</style><h1>The Harbour Gazette</h1>"
        f"<div class=c>{paragraphs(PROSE * 2)}</div>"
    )
    yield "columns", "sections", (
        f"{en}{two}</style><h1>Clocks</h1><p>{PROSE[6]}</p><h2>First part</h2><div class=c>{paragraphs(PROSE[:4])}</div>"
        f"<h2>Second part</h2><div class=c>{paragraphs(PROSE[3:7])}</div>"
    )
    yield "columns", "sidebar", (
        f"{en} aside{{position:absolute;left:125mm;top:18mm;width:42mm;font:9pt/1.35 'Liberation Sans';background:#eee;padding:3mm}}"
        f"main{{width:115mm}}</style><h1>The two clocks</h1><main>{paragraphs(PROSE[:5])}</main>"
        f"<aside><b>At a glance</b><p>{NOTES[1]}</p><p>{NOTES[2]}</p></aside>"
    )
    yield "business", "invoice", (
        f"{en} body{{font:10pt/1.45 'Liberation Sans'}}table{{width:100%;border-collapse:collapse;margin:6mm 0}}"
        "td,th{text-align:left;padding:2mm;border-bottom:.3mm solid #999}td:nth-child(n+2),th:nth-child(n+2){text-align:right}"
        ".two{display:flex;justify-content:space-between}</style><h1>Invoice 2025-0417</h1>"
        "<p>Harbour Supplies Ltd, 12 Quay Street, Port Ellen</p><p>Bill to: Museum of Clocks, 4 Church Lane</p>"
        "<p>Invoice date: 14 March 2025</p><p>Due date: 13 April 2025</p>"
        "<table>"
        + rows([["Description", "Quantity", "Unit price", "Amount"]], "th")
        + rows(
            [
                ["Clock oil, 50 ml bottle", "12", "$4.25", "$51.00"],
                ["Brass pendulum rod", "2", "$38.50", "$77.00"],
                ["Glass dome, hand blown", "1", "$145.00", "$145.00"],
                ["Labour, hours", "6.5", "$60.00", "$390.00"],
            ]
        )
        + "</table><p>Subtotal: $663.00</p><p>Sales tax (8%): $53.04</p><p><b>Total due: $716.04</b></p>"
        "<p>Please pay within 30 days and quote the invoice number. Thank you for your business.</p>"
    )
    yield "business", "letter", (
        f"{en} .r{{text-align:right}}</style><p class=r>Museum of Clocks<br>4 Church Lane<br>Port Ellen</p><p>3 June 2025</p>"
        f"<p>Dear Ms Alvarez,</p>{paragraphs(PROSE[4:7])}<ol><li>Send the padded box back by post.</li><li>Keep the chronometer dry.</li>"
        "<li>Sign and return the second copy.</li></ol><p>Yours sincerely,</p><p>R. Okafor<br>Keeper of Instruments</p>"
    )
    yield "business", "financial", (
        f"{en} table{{width:100%;border-collapse:collapse}}td{{padding:1.2mm 0}}td+td{{text-align:right;width:24mm}}"
        ".t td{border-top:.3mm solid;font-weight:bold}</style><h1>Statement of income</h1>"
        f"<p>{NOTES[0]}</p><table>"
        + rows(
            [
                ["", "2025", "2024", "Change"],
                ["Admissions", "1,204", "1,118", "7.7%"],
                ["Shop sales", "386", "402", "(4.0%)"],
                ["Grants and gifts", "950", "875", "8.6%"],
            ]
        )
        + rows([["Total income", "2,540", "2,395", "6.1%"]]).replace("<tr>", "<tr class=t>")
        + rows([["Salaries", "1,310", "1,266", "3.5%"], ["Repairs to the roof", "412", "95", "333.7%"]])
        + rows([["Surplus", "818", "1,034", "(20.9%)"]]).replace("<tr>", "<tr class=t>")
        + f"</table><h2>Notes</h2>{paragraphs(NOTES[1:])}"
    )
    sideways = "p{writing-mode:vertical-rl;margin:0 0 0 4mm}h1{writing-mode:vertical-rl}"
    yield "turned", "css-sideways", (
        f"{en} body{{display:flex;flex-direction:row-reverse;justify-content:flex-start;height:230mm}}{sideways}</style>"
        f"<h1>The two clocks</h1>{paragraphs(PROSE[:5])}"
    )
    for degrees in (3, 12, 30):
        yield "turned", f"skewed-{degrees}", (
            f"{en} div{{transform:rotate({degrees}deg);width:120mm;margin:45mm 25mm}}</style><div>{paragraphs(PROSE[:3])}</div>"
        )
    yield "turned", "margin-stamp", (
        f"{en} b{{position:absolute;left:-12mm;top:60mm;writing-mode:vertical-rl;transform:rotate(180deg);color:#999}}</style>"
        f"<h1>The two clocks</h1>{paragraphs(PROSE)}<b>Draft of 3 June 2025, not for circulation</b>"
    )
    for name in LANGUAGES:
        group = {"arabic": "arabic-script", "persian": "arabic-script", "urdu": "arabic-script", "hebrew": "hebrew"}.get(
            name.split("-")[0], name.split("-")[0]
        )
        yield group, name, language_page(name)
    for name in ("arabic", "hebrew", "hebrew-mixed"):
        group = "hebrew" if "hebrew" in name else "arabic-script"
        yield group, name + "-two-columns", re.sub(
            r"</h1>(.*)", r"</h1><div>\1\1\1</div>", language_page(name, " div{columns:2;column-gap:8mm;font-size:10.5pt}")
        )
    for name in ("japanese", "chinese-traditional"):
        yield "vertical", name + "-vertical", language_page(name, " html{writing-mode:vertical-rl}body{height:150mm}")
    yield "chinese", "chinese-justified", language_page("chinese-simplified", " p{text-align:justify;letter-spacing:.06em}")
    yield "japanese", "japanese-two-columns", re.sub(
        r"</h1>(.*)", r"</h1><div>\1\1</div>", language_page("japanese", " div{columns:2;column-gap:8mm;font-size:10pt}")
    )


def typed_text(page):
    """The text of a page's source, in the order it was typed."""
    page = re.sub(r"<style>.*?</style>", "", page, flags=re.S)
    page = re.sub(r"</(?:p|h1|h2|tr|li|div|aside|b)>|<br>", "\n", page)
    page = re.sub(r"</t[dh]>", " ", page)
    if "<ol>" in page:
        items = iter(range(1, 100))
        page = re.sub(r"<li>", lambda _: f"{next(items)}. ", page)
    text = html.unescape(re.sub(r"<i>(\d+)</i>", r"\1 ", page))
    return re.sub(r"<[^>]*>", "", text).replace("\u00ad", "")


TEX_BODY = r"""
\begin{abstract}
%s
\end{abstract}
\section{Introduction}
%s

%s
\section{Method}
Let $x$ be the reading of the first clock.\footnote{The customs house clock.} %s
\begin{figure}[t]\centering\rule{0.7\linewidth}{28mm}\caption{The harbour as the engineer saw it.}\end{figure}

%s
\subsection{Limits}
%s
\begin{itemize}\item The clocks are old. \item The pigeons are not.\end{itemize}
\section{Results}
%s

%s
"""


def latex_documents():
    p = PROSE
    body = TEX_BODY % (p[6], p[0], p[1], p[4], p[2], p[3], p[5], p[6])
    title = r"\title{On Towns with Two Clocks}\author{R. Okafor \and L. Alvarez}\date{June 2025}"
    # Where a figure or a footnote belongs in the text is a matter of taste, so the text holds
    # them where the page shows them: the figure at the top, the footnote under its column.
    parts = {
        "head": ["On Towns with Two Clocks", "R. Okafor L. Alvarez", "June 2025"],
        "figure": ["Figure 1: The harbour as the engineer saw it."],
        "note": ["1 The customs house clock."],
        "body": [
            "Abstract", p[6], "1 Introduction", p[0], p[1], "2 Method",
            "Let x be the reading of the first clock.1 " + p[4], p[2], "2.1 Limits", p[3],
            "• The clocks are old.", "• The pigeons are not.", "3 Results", p[5], p[6],
        ],
    }  # fmt: skip
    plain = body.replace(r"\begin{figure}[t]\centering\rule{0.7\linewidth}{28mm}\caption{The harbour as the engineer saw it.}\end{figure}", "")
    plain = plain.replace(r"\footnote{The customs house clock.}", "")
    plain_text = [*parts["head"], *(t.replace("clock.1 ", "clock. ") for t in parts["body"])]
    preamble = r"\usepackage[T1]{fontenc}\usepackage{lmodern}\usepackage[a4paper,margin=22mm]{geometry}\begin{document}\maketitle "
    end = r"\thispagestyle{empty}\end{document}"
    for name, options, text in (
        ("one-column", "11pt", plain),
        ("two-column", "10pt,twocolumn", plain),
    ):
        yield "papers", name, rf"\documentclass[{options}]{{article}}{title}{preamble}{text}{end}", "\n".join(plain_text)
    footnote = body.replace(r"\begin{figure}[t]\centering\rule{0.7\linewidth}{28mm}\caption{The harbour as the engineer saw it.}\end{figure}", "")
    yield "papers", "footnote", rf"\documentclass[11pt]{{article}}{title}{preamble}{footnote}{end}", "\n".join(
        [*parts["head"], *parts["body"], *parts["note"]]
    )
    yield "papers", "old-fonts", (
        rf"\documentclass[10pt,twocolumn]{{article}}{title}\begin{{document}}\maketitle {plain}{end}"
    ), "\n".join(plain_text)


def reportlab_documents():
    from reportlab.lib.pagesizes import A4
    from reportlab.pdfbase import pdfmetrics
    from reportlab.pdfbase.cidfonts import UnicodeCIDFont
    from reportlab.pdfbase.pdfmetrics import stringWidth
    from reportlab.pdfgen import canvas

    def lines(text, font, size, width):
        line = ""
        for word in text.split():
            if line and stringWidth(line + " " + word, font, size) > width:
                yield line
                line = word
            else:
                line = (line + " " + word).strip()
        yield line

    def invoice(path):
        c = canvas.Canvas(path, pagesize=A4)
        out = []

        def put(x, y, text, font="Helvetica", size=10, right=False):
            c.setFont(font, size)
            (c.drawRightString if right else c.drawString)(x, y, text)
            out.append(text)

        put(50, 780, "Harbour Supplies Ltd", "Helvetica-Bold", 16)
        put(545, 780, "INVOICE", "Helvetica-Bold", 16, True)
        for i, (a, b) in enumerate(
            [("12 Quay Street", "Number: 2025-0417"), ("Port Ellen", "Date: 14 March 2025"), ("Tel. 555 0134", "Terms: 30 days")]
        ):
            put(50, 760 - 14 * i, a)
            put(545, 760 - 14 * i, b, right=True)
        y = 690
        for row in [
            ("Item", "Qty", "Price", "Total"),
            ("Clock oil, 50 ml", "12", "4.25", "51.00"),
            ("Pendulum rod", "2", "38.50", "77.00"),
            ("Glass dome", "1", "145.00", "145.00"),
        ]:
            put(50, y, row[0])
            for x, cell in zip((330, 430, 545), row[1:]):
                put(x, y, cell, right=True)
            y -= 18
        put(430, y - 10, "Total due", "Helvetica-Bold", 10, True)
        put(545, y - 10, "273.00", "Helvetica-Bold", 10, True)
        c.save()
        return " ".join(out)

    def columns_row_by_row(path):
        """Two columns drawn line by line across the page, as some report writers do."""
        c = canvas.Canvas(path, pagesize=A4)
        c.setFont("Times-Roman", 10)
        left = list(lines(" ".join(PROSE[:4]), "Times-Roman", 10, 235))
        right = list(lines(" ".join(PROSE[3:7]), "Times-Roman", 10, 235))
        for i in range(max(len(left), len(right))):
            for x, column in ((50, left), (310, right)):
                if i < len(column):
                    c.drawString(x, 780 - 13 * i, column[i])
        c.save()
        return "\n".join(left + right)

    def word_by_word(path):
        """Every word placed on its own, without a space character."""
        c = canvas.Canvas(path, pagesize=A4)
        c.setFont("Helvetica", 10.5)
        y = 780
        for text in PROSE:
            for line in lines(text, "Helvetica", 10.5, 480):
                x = 55
                for word in line.split():
                    c.drawString(x, y, word)
                    x += stringWidth(word + " ", "Helvetica", 10.5)
                y -= 14
            y -= 6
        c.save()
        return "\n".join(PROSE)

    def letter_by_letter(path):
        """Every letter placed on its own, as some CAD and typesetting programs do."""
        c = canvas.Canvas(path, pagesize=A4)
        c.setFont("Helvetica", 10.5)
        y = 780
        for text in PROSE[:4]:
            for line in lines(text, "Helvetica", 10.5, 480):
                x = 55
                for letter in line:
                    if letter != " ":
                        c.drawString(x, y, letter)
                    x += stringWidth(letter, "Helvetica", 10.5)
                y -= 14
            y -= 6
        c.save()
        return "\n".join(PROSE[:4])

    def standard_cjk(name, font):
        def draw(path):
            """A font that is named and not embedded, as reportlab prints Asian text."""
            pdfmetrics.registerFont(UnicodeCIDFont(font))
            c = canvas.Canvas(path, pagesize=A4)
            c.setFont(font, 11)
            y = 780
            text = LANGUAGES[name][2].strip()
            for paragraph in text.split("\n"):
                for i in range(0, len(paragraph), 40):
                    c.drawString(55, y, paragraph[i : i + 40])
                    y -= 17
                y -= 6
            c.save()
            return text

        return draw

    yield "business", "invoice-reportlab", invoice
    yield "columns", "row-by-row", columns_row_by_row
    yield "latin", "word-by-word", word_by_word
    yield "latin", "letter-by-letter", letter_by_letter
    yield "japanese", "japanese-not-embedded", standard_cjk("japanese", "HeiseiMin-W3")
    yield "chinese", "chinese-not-embedded", standard_cjk("chinese-simplified", "STSong-Light")
    yield "korean", "korean-not-embedded", standard_cjk("korean", "HYSMyeongJo-Medium")


def turn_pages(source, target, degrees, content):
    """Sets /Rotate, or turns the content itself and leaves /Rotate alone."""
    import pypdf

    writer = pypdf.PdfWriter(clone_from=source)
    for page in writer.pages:
        page.rotate(degrees)
        if content:
            page.transfer_rotation_to_content()
    writer.write(target)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("out", type=pathlib.Path)
    parser.add_argument("--chromium", default=shutil.which("chromium") or shutil.which("google-chrome") or "/opt/pw-browsers/chromium")
    args = parser.parse_args()

    def pair(category, name, text):
        folder = args.out / category
        folder.mkdir(parents=True, exist_ok=True)
        (folder / f"{name}.txt").write_text(re.sub(r"[ \t]*\n\s*", "\n", text).strip() + "\n", encoding="utf-8")
        return (folder / f"{name}.pdf").resolve()

    with tempfile.TemporaryDirectory() as scratch:
        scratch = pathlib.Path(scratch)
        if shutil.which(args.chromium):
            for category, name, page in chromium_documents():
                source = scratch / f"{name}.html"
                source.write_text("<!DOCTYPE html><meta charset=utf-8>" + page, encoding="utf-8")
                target = pair(category, name, typed_text(page))
                command = [args.chromium, "--headless", "--no-sandbox", "--disable-gpu", "--no-pdf-header-footer"]
                command += ["--disable-background-networking", "--disable-component-update"]
                subprocess.run([*command, f"--print-to-pdf={target}", source.as_uri()], check=True, capture_output=True)
        else:
            print("no Chromium: skipping what it prints")
        if shutil.which("pdflatex"):
            for category, name, source, text in latex_documents():
                (scratch / f"{name}.tex").write_text(source, encoding="utf-8")
                command = ["pdflatex", "-interaction=batchmode", "-halt-on-error", f"{name}.tex"]
                for _ in range(2):
                    subprocess.run(command, cwd=scratch, check=True, capture_output=True)
                shutil.copy(scratch / f"{name}.pdf", pair(category, name, text))
        else:
            print("no pdflatex: skipping the papers")
        for category, name, draw in reportlab_documents():
            target = pair(category, name, "")
            pair(category, name, draw(str(target)))
        for category, name in (("latin", "plain"), ("columns", "two"), ("arabic-script", "arabic"), ("japanese", "japanese")):
            source = args.out / category / f"{name}.pdf"
            if source.exists():
                text = source.with_suffix(".txt").read_text(encoding="utf-8")
                for degrees in (90, 180, 270):
                    for kind, content in (("rotate", False), ("drawn", True)):
                        turn_pages(source, pair("turned", f"{name}-{kind}-{degrees}", text), degrees, content)
    print(len(list(args.out.rglob("*.pdf"))), "documents")


if __name__ == "__main__":
    main()
