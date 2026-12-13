#!/usr/bin/env python3
"""Build a frequency-ranked conversational English dictionary + bigrams for X4 Pro autocorrect.

Combines OpenSubtitles conversational word frequencies (/tmp/en_50k.txt, MIT hermitdave/FrequencyWords)
with Google 10k (/tmp/google-10000.txt) validated against /usr/share/dict/words + regular inflections
and curated modern/tech vocabulary, with true Zipfian negative log-frequency priors (0..255).
"""

import math
from pathlib import Path

OUT_PATH = Path(__file__).resolve().parents[1] / "main/ios_dict_x4pro.h"
SUBS_PATH = Path("/tmp/en_50k.txt")
GOOGLE_PATH = Path("/tmp/google-10000.txt")
SYS_DICT = Path("/usr/share/dict/words")

# Everyday conversational, texting, and hardware words guaranteed high priority
EXTRA_WORDS = [
    "hey", "hi", "hello", "yeah", "yep", "yup", "nope", "okay", "ok", "thanks", "thank",
    "please", "sorry", "cool", "awesome", "great", "nice", "good", "wow", "lol",
    "haha", "hahaha", "sure", "maybe", "probably", "definitely", "actually",
    "basically", "literally", "totally", "really", "pretty", "super", "very",
    "going", "doing", "getting", "looking", "working", "typing", "testing",
    "trying", "using", "making", "taking", "coming", "seeing", "saying", "thinking",
    "feeling", "wanted", "needed", "looks", "works", "feels", "seems", "means",
    "friends", "guys", "everyone", "someone", "anyone", "something", "anything",
    "nothing", "everything", "today", "tomorrow", "yesterday", "tonight", "later",
    "soon", "minute", "minutes", "hour", "hours", "morning", "afternoon", "evening",
    "weekend", "lunch", "dinner", "coffee", "breakfast", "home", "office", "phone",
    "text", "texting", "message", "messages", "chat", "email", "call", "meeting",
    "gonna", "wanna", "gotta", "kinda", "sorta", "dunno", "bye", "alright",
    # Tech / Pebble / e-ink / keyboard vocabulary
    "pebble", "iphone", "ipad", "android", "watch", "smartwatch", "eink", "epaper",
    "screen", "display", "keyboard", "keyboards", "touch", "touchscreen", "finger",
    "fingers", "fingering", "thumb", "thumbs", "button", "buttons", "fast", "faster",
    "fastest", "slow", "slower", "refresh", "ghosting", "contrast", "grayscale",
    "pixel", "pixels", "frame", "frames", "autocorrect", "dictionary", "predict",
    "prediction", "demo", "firmware", "hardware", "software", "battery", "wifi",
    "bluetooth", "serial", "usb", "waveshare", "watchy", "xteink", "pro", "light",
    "dark", "black", "blacker", "white", "clean", "clear", "send", "sent", "reply",
    "world", "quick", "brown", "fox", "jumps", "lazy", "dog", "eric", "core",
    "devices", "app", "apps", "bug", "bugs", "fix", "fixed", "code", "coding",
    "build", "flash", "test", "update", "updated", "scroll", "swipe", "tap", "taps",
    "tapping", "press", "pressed", "type", "typed", "typo", "typos", "word", "words",
    "letter", "letters", "space", "spacebar", "shift", "return", "delete", "cursor",
    "email", "emails", "website", "internet", "online", "offline", "laptop", "tablet",
    "camera", "video", "photo", "photos", "music", "podcast", "weather", "calendar",
    "slack", "github", "google", "apple", "linux", "macos", "windows", "python",
]

# Non-word abbreviations, OCR/subtitle noise, and typo traps to exclude
STOP_JUNK = {
    # Web / code / subtitle noise 3+ letters
    "www", "com", "org", "net", "edu", "gov", "html", "htm", "php", "asp", "jsp",
    "xml", "css", "gif", "jpg", "jpeg", "png", "pdf", "doc", "xls", "ppt", "zip",
    "exe", "dll", "src", "var", "std", "tmp", "usr", "etc", "bin", "dev", "url",
    "uri", "cgi", "sql", "ftp", "ssh", "tcp", "udp", "dns", "ssl", "tls", "rss",
    "faq", "mfg", "qty", "sku", "isbn", "issn", "utc", "gmt", "est", "pst", "cst",
    "mst", "jan", "feb", "mar", "apr", "jun", "jul", "aug", "sep", "oct", "nov",
    "dec", "mon", "tue", "wed", "thu", "fri", "sat", "sun", "teh", "hte", "adn",
    "taht", "thsi", "waht", "woudl", "coudl", "shoudl", "recieve", "seperate",
    "int", "str", "char", "bool", "void", "null", "img", "div", "span", "href",
    "alt", "nav", "btn", "cfg", "idx", "cnt", "len", "ptr",
    # Subtitle / interjection / typo-trap 3-letter words that steal real typos
    "hmm", "huh", "ugh", "umm", "ahh", "ooh", "uhh", "heh", "pff", "shh", "tsk",
    "nah", "yah", "yeh", "hah", "bah", "meh", "ooh", "aah", "ew", "oof", "pft",
    "gkw", "fkr", "yiu", "snd", "wut", "dis", "dat", "cos", "cuz", "tho", "fyi",
    "tbh", "imo", "brb", "afk", "smh", "irl", "ngl", "omg", "wtf", "idk",
    "abo", "aba", "ado", "aga", "alb", "alp", "ama", "ami", "ana", "ani", "apo",
    "ava", "ave", "awa", "awn", "baa", "bel", "ben", "bis", "boa", "bop", "bub",
    "bur", "caw", "cel", "cep", "chi", "cig", "cob", "cod", "col", "con", "coo",
    "cor", "cot", "cox", "coy", "cud", "cur", "dab", "dag", "dal", "daw", "deb",
    "dee", "del", "den", "dib", "dif", "din", "dit", "dob", "doe", "dom", "don",
    "dor", "dos", "dow", "dub", "dud", "dui", "dun", "duo", "dup", "ear", "ebb",
    "ecu", "edh", "eel", "eff", "efs", "eft", "eld", "elf", "elk", "elm", "els",
    "eme", "ems", "emu", "eng", "ens", "eon", "erg", "ern", "err", "ers", "ess",
    "eta", "eth", "ewe", "fab", "fad", "fag", "fah", "fay", "fed", "feh", "fem",
    "fen", "fer", "fet", "feu", "fey", "fez", "fib", "fid", "fie", "fil", "fin",
    "fip", "fir", "fob", "foe", "fog", "foh", "fon", "fop", "fou", "foy", "fro",
    "fub", "fud", "fug", "gab", "gad", "gae", "gag", "gal", "gam", "gan", "gar",
    "gat", "ged", "gee", "gel", "gen", "gey", "ghi", "gib", "gid", "gie", "gig",
    "gin", "gip", "git", "gnu", "goa", "gob", "goo", "gor", "gos", "gox", "goy",
    "gul", "gum", "gup", "guv", "gyp", "had", "hae", "hag", "haj", "hao", "hap",
    "haw", "heh", "hep", "hes", "het", "hew", "hex", "hic", "hie", "hin", "hob",
    "hod", "hoe", "hog", "hon", "hoo", "hoy", "hub", "hue", "hun", "hup", "hwan",
    "hyp", "ich", "ick", "ids", "iff", "ifs", "igg", "ilk", "imp", "ins", "ion",
    "ire", "irk", "ism", "jag", "jib", "jig", "jin", "joe", "jot", "jow", "jug",
    "jun", "jus", "jut", "kab", "kae", "kaf", "kas", "kat", "kay", "kea", "kef",
    "keg", "ken", "kep", "kex", "khi", "kif", "kin", "kip", "kir", "kis", "koa",
    "kob", "koi", "kop", "kor", "kos", "kue", "kye", "lac", "lad", "lag", "lam",
    "lar", "las", "lat", "lav", "lax", "lea", "lek", "leu", "lev", "lex", "ley",
    "lez", "lib", "lin", "lis", "lob", "loo", "lop", "lug", "lum", "luv", "lux",
    "lye", "mac", "mae", "mag", "mar", "mas", "maw", "med", "meg", "mel", "mem",
    "men", "met", "mew", "mho", "mib", "mic", "mid", "mig", "mil", "mim", "mir",
    "mis", "moa", "moc", "mog", "mol", "mon", "moo", "mor", "mos", "mot", "mow",
    "mun", "mus", "mut", "myc", "nab", "nae", "nag", "nam", "nan", "naw", "nay",
    "neb", "nee", "neg", "nib", "nil", "nim", "nip", "nit", "nix", "nob", "nog",
    "noh", "nom", "noo", "nor", "nos", "nth", "nub", "nun", "nus", "oaf", "oar",
    "oat", "oba", "obe", "obi", "oca", "oda", "ods", "oes", "oho", "ohs", "oil",
    "oka", "oke", "ole", "oms", "ono", "ons", "oof", "ooh", "oot", "ope", "ops",
    "ora", "orb", "orc", "ore", "ors", "ort", "ose", "oud", "ova", "owe", "owl",
    "oxo", "oxy", "pac", "pah", "pal", "pam", "pap", "par", "pas", "paw", "pax",
    "pea", "pec", "ped", "pee", "peg", "peh", "pep", "per", "pes", "pew", "phi",
    "pht", "pia", "pic", "pig", "pip", "pis", "piu", "pix", "ply", "pod", "poh",
    "poi", "pol", "pom", "pow", "pox", "pry", "psi", "pub", "pud", "pug", "pul",
    "pun", "pup", "pur", "pus", "pya", "pye", "pyx", "qat", "qis", "qua", "rad",
    "rag", "rah", "rai", "raj", "ram", "ran", "rap", "ras", "rax", "reb", "rec",
    "ree", "ref", "reg", "rei", "rem", "rep", "res", "ret", "rev", "rex", "rho",
    "ria", "rib", "rid", "rif", "rig", "rim", "rin", "rob", "roc", "rod", "roe",
    "rom", "roo", "rot", "rue", "rug", "rum", "rut", "rya", "rye", "sab", "sac",
    "sae", "sag", "sal", "sap", "sau", "saw", "sax", "sec", "see", "seg", "sei",
    "sel", "sen", "ser", "sha", "she", "shh", "shy", "sib", "sic", "sim", "sin",
    "sip", "sir", "sis", "six", "ska", "ski", "sky", "sly", "sob", "sod", "sol",
    "som", "son", "sop", "sos", "sot", "sou", "sow", "sox", "soy", "spa", "spy",
    "sri", "sty", "sub", "sud", "sue", "sum", "sun", "sup", "suq", "syn", "tab",
    "tad", "tae", "tag", "taj", "tam", "tan", "tao", "tap", "tar", "tas", "tat",
    "tau", "tav", "taw", "tax", "tea", "ted", "tee", "teg", "tel", "ten", "tet",
    "tew", "the", "tho", "thy", "tic", "tie", "til", "tin", "tip", "tis", "tit",
    "tod", "toe", "tog", "tom", "ton", "too", "top", "tor", "tot", "tow", "toy",
    "try", "tsk", "tub", "tug", "tui", "tun", "tup", "tut", "tux", "twa", "two",
    "tye", "udo", "ugh", "uke", "ulu", "umm", "ump", "uns", "upo", "ups", "urb",
    "urd", "urn", "urp", "use", "uta", "ute", "uts", "vac", "van", "var", "vas",
    "vat", "vau", "vav", "vaw", "vee", "veg", "vet", "vex", "via", "vid", "vie",
    "vig", "vim", "vis", "voe", "vow", "vox", "vug", "vum", "wab", "wad", "wae",
    "wag", "wan", "wap", "war", "was", "wat", "waw", "wax", "way", "web", "wed",
    "wee", "wen", "wet", "wha", "who", "why", "wig", "win", "wis", "wit", "wiz",
    "woe", "wog", "wok", "won", "woo", "wop", "wos", "wot", "wow", "wry", "wud",
    "wus", "wye", "wyn", "xis", "yag", "yah", "yak", "yam", "yap", "yar", "yaw",
    "yay", "yea", "yeh", "yen", "yep", "yes", "yet", "yew", "yid", "yin", "yip",
    "yob", "yod", "yok", "yom", "yon", "you", "yow", "yuk", "yum", "yup", "zag",
    "zap", "zas", "zax", "zed", "zee", "zek", "zep", "zig", "zin", "zip", "zit",
    "zoa", "zoo", "zuz", "zzz",
}
# Wait — make sure we NEVER accidentally exclude real common 3-letter words!
REAL_3_ALLOW = {
    "act", "add", "age", "ago", "aid", "aim", "air", "all", "and", "ant", "any",
    "ape", "app", "apt", "arc", "are", "ark", "arm", "art", "ash", "ask", "ate",
    "awe", "axe", "bad", "bag", "ban", "bar", "bat", "bay", "bed", "bee", "beg",
    "bet", "bid", "big", "bin", "bio", "bit", "bow", "box", "boy", "bra", "bro",
    "bud", "bug", "bum", "bun", "bus", "but", "buy", "bye", "cab", "cam", "can",
    "cap", "car", "cat", "cop", "cow", "cry", "cub", "cue", "cup", "cut", "dad",
    "dam", "day", "den", "dew", "did", "die", "dig", "dim", "dip", "dog", "dot",
    "dry", "dub", "due", "dug", "duo", "dye", "ear", "eat", "ebb", "egg", "ego",
    "elf", "elk", "elm", "end", "era", "eve", "eye", "fan", "far", "fat", "fax",
    "fed", "fee", "few", "fib", "fig", "fin", "fir", "fit", "fix", "flu", "fly",
    "foe", "fog", "for", "fox", "fry", "fun", "fur", "gag", "gap", "gas", "gay",
    "gel", "gem", "get", "gig", "gin", "god", "got", "gum", "gun", "gut", "guy",
    "gym", "had", "ham", "has", "hat", "hay", "hem", "hen", "her", "hew", "hex",
    "hey", "hid", "him", "hip", "his", "hit", "hog", "hop", "hot", "how", "hub",
    "hue", "hug", "hum", "hut", "ice", "icy", "ill", "imp", "ink", "inn", "ion",
    "ire", "irk", "its", "ivy", "jab", "jam", "jar", "jaw", "jay", "jet", "jig",
    "job", "jog", "jot", "joy", "jug", "jut", "keg", "key", "kid", "kin", "kit",
    "lab", "lad", "lag", "lap", "law", "lax", "lay", "led", "leg", "let", "lid",
    "lie", "lip", "lit", "lob", "log", "lol", "lot", "low", "lug", "mad", "man",
    "map", "mar", "mat", "maw", "max", "may", "men", "met", "mic", "mid", "mix",
    "mob", "mod", "mom", "mop", "mow", "mud", "mug", "mum", "nab", "nag", "nap",
    "nay", "net", "new", "nil", "nip", "nit", "nod", "nor", "not", "now", "nub",
    "nun", "nut", "oaf", "oak", "oar", "oat", "odd", "ode", "off", "oft", "oil",
    "old", "one", "opt", "orb", "ore", "our", "out", "ova", "owe", "owl", "own",
    "pad", "pal", "pan", "par", "pat", "paw", "pay", "pea", "peg", "pen", "pep",
    "per", "pet", "pew", "pie", "pig", "pin", "pit", "ply", "pod", "pop", "pot",
    "pow", "pro", "pry", "pub", "pug", "pun", "pup", "put", "rad", "rag", "ram",
    "ran", "rap", "rat", "raw", "ray", "red", "ref", "rep", "rev", "rib", "rid",
    "rig", "rim", "rip", "rob", "rod", "roe", "rot", "row", "rub", "rug", "rum",
    "run", "rut", "rye", "sac", "sad", "sag", "sap", "sat", "saw", "say", "sea",
    "sec", "see", "set", "sew", "sex", "she", "shy", "sin", "sip", "sir", "sis",
    "sit", "six", "ski", "sky", "sly", "sob", "sod", "son", "sop", "sot", "sow",
    "soy", "spa", "spy", "sty", "sub", "sue", "sum", "sun", "sup", "tab", "tad",
    "tag", "tan", "tap", "tar", "tat", "tax", "tea", "ten", "the", "thy", "tic",
    "tie", "tin", "tip", "toe", "ton", "too", "top", "tot", "tow", "toy", "try",
    "tub", "tug", "two", "urn", "usb", "use", "van", "vat", "vet", "vex", "via",
    "vid", "vie", "vim", "vow", "wad", "wag", "wan", "war", "was", "wax", "way",
    "web", "wed", "wee", "wet", "who", "why", "wig", "win", "wit", "wiz", "woe",
    "wok", "won", "woo", "wow", "wry", "yak", "yam", "yap", "yaw", "yay", "yea",
    "yen", "yep", "yes", "yet", "yew", "yin", "you", "yuk", "yum", "yup", "zap",
    "zen", "zig", "zip", "zit", "zoo",
}
STOP_JUNK = STOP_JUNK - REAL_3_ALLOW

VALID_SHORT_2 = {
    "am", "an", "as", "at", "be", "by", "do", "go", "he", "hi", "if", "in",
    "is", "it", "me", "my", "no", "of", "oh", "ok", "on", "or", "so", "to",
    "up", "us", "we",
}

# Contraction auto-replacements (typed without apostrophe -> proper English)
CONTRACTIONS = [
    ("im", "I'm"),
    ("ive", "I've"),
    ("ill", "I'll"),
    ("id", "I'd"),
    ("dont", "don't"),
    ("cant", "can't"),
    ("wont", "won't"),
    ("didnt", "didn't"),
    ("doesnt", "doesn't"),
    ("isnt", "isn't"),
    ("arent", "aren't"),
    ("wasnt", "wasn't"),
    ("werent", "weren't"),
    ("havent", "haven't"),
    ("hasnt", "hasn't"),
    ("hadnt", "hadn't"),
    ("wouldnt", "wouldn't"),
    ("couldnt", "couldn't"),
    ("shouldnt", "shouldn't"),
    ("youre", "you're"),
    ("youve", "you've"),
    ("youll", "you'll"),
    ("youd", "you'd"),
    ("theyre", "they're"),
    ("theyve", "they've"),
    ("theyll", "they'll"),
    ("weve", "we've"),
    ("thats", "that's"),
    ("whats", "what's"),
    ("whos", "who's"),
    ("wheres", "where's"),
    ("heres", "here's"),
    ("theres", "there's"),
    ("hes", "he's"),
    ("shes", "she's"),
    ("lets", "let's"),
    ("aint", "ain't"),
    ("itll", "it'll"),
    ("thatll", "that'll"),
    ("therell", "there'll"),
    ("couldve", "could've"),
    ("wouldve", "would've"),
    ("shouldve", "should've"),
    ("mightve", "might've"),
    ("mustve", "must've"),
]

# High-frequency everyday conversational English bigrams for Bayesian context boost
BIGRAMS = [
    # High-frequency prepositional & grammatical pairs
    ("of", "the"), ("in", "the"), ("to", "the"), ("on", "the"), ("for", "the"),
    ("at", "the"), ("from", "the"), ("with", "the"), ("by", "the"), ("about", "the"),
    ("into", "the"), ("over", "the"), ("under", "the"), ("all", "the"), ("and", "the"),
    ("but", "the"), ("is", "the"), ("was", "the"), ("are", "the"), ("were", "the"),
    ("on", "this"), ("in", "this"), ("for", "this"), ("with", "this"), ("of", "this"),
    ("to", "this"), ("at", "this"), ("like", "this"), ("do", "this"), ("try", "this"),
    ("see", "this"), ("check", "this"), ("on", "that"), ("in", "that"), ("for", "that"),
    ("to", "be"), ("to", "do"), ("to", "get"), ("to", "go"), ("to", "see"),
    ("to", "make"), ("to", "have"), ("to", "know"), ("to", "take"), ("to", "say"),
    ("to", "use"), ("to", "type"), ("to", "work"), ("to", "test"), ("to", "try"),
    ("to", "fix"), ("to", "send"), ("to", "find"), ("to", "keep"), ("to", "help"),
    ("to", "you"), ("for", "you"), ("with", "you"), ("see", "you"), ("thank", "you"),
    ("love", "you"), ("miss", "you"), ("tell", "you"), ("ask", "you"), ("show", "you"),
    ("of", "a"), ("in", "a"), ("is", "a"), ("was", "a"), ("as", "a"),
    ("have", "a"), ("has", "a"), ("get", "a"), ("got", "a"), ("need", "a"),
    ("want", "a"), ("like", "a"), ("not", "a"), ("for", "a"), ("with", "a"),
    ("a", "lot"), ("a", "bit"), ("a", "few"), ("a", "good"), ("a", "great"),
    ("a", "new"), ("a", "little"), ("a", "big"), ("a", "real"), ("a", "fast"),
    # Pronoun + verb / modal conversational core
    ("i", "am"), ("i", "can"), ("i", "have"), ("i", "will"), ("i", "would"),
    ("i", "think"), ("i", "want"), ("i", "need"), ("i", "know"), ("i", "like"),
    ("i", "love"), ("i", "see"), ("i", "got"), ("i", "was"), ("i", "just"),
    ("i", "still"), ("i", "also"), ("i", "dont"), ("i", "cant"), ("i", "mean"),
    ("i'm", "not"), ("i'm", "going"), ("i'm", "trying"), ("i'm", "typing"),
    ("i'm", "just"), ("i'm", "here"), ("i'm", "good"), ("i'm", "sure"),
    ("you", "are"), ("you", "can"), ("you", "have"), ("you", "will"), ("you", "would"),
    ("you", "know"), ("you", "want"), ("you", "need"), ("you", "think"), ("you", "see"),
    ("you", "get"), ("you", "got"), ("you", "like"), ("you", "do"), ("you", "did"),
    ("we", "are"), ("we", "can"), ("we", "have"), ("we", "will"), ("we", "need"),
    ("we", "should"), ("they", "are"), ("they", "can"), ("they", "have"),
    ("he", "is"), ("he", "was"), ("she", "is"), ("she", "was"),
    ("it", "is"), ("it", "was"), ("it", "will"), ("it", "can"), ("it", "works"),
    ("it", "looks"), ("it", "feels"), ("it", "seems"), ("it", "does"),
    ("this", "is"), ("this", "was"), ("this", "works"), ("this", "looks"),
    ("this", "and"), ("this", "one"), ("this", "way"), ("this", "time"),
    ("that", "is"), ("that", "was"), ("that", "works"), ("that", "looks"),
    ("that", "you"), ("that", "it"), ("that", "we"), ("that", "i"),
    # Questions & "see how ..." / "can type ..." / "how fast ..."
    ("see", "how"), ("see", "what"), ("see", "if"), ("see", "the"), ("see", "it"),
    ("and", "see"), ("and", "then"), ("and", "it"), ("and", "i"), ("and", "you"),
    ("and", "this"), ("and", "that"), ("and", "how"), ("and", "now"),
    ("how", "are"), ("how", "to"), ("how", "much"), ("how", "many"), ("how", "fast"),
    ("how", "far"), ("how", "well"), ("how", "good"), ("how", "it"), ("how", "this"),
    ("how", "do"), ("how", "did"), ("how", "can"), ("how", "about"), ("how", "long"),
    ("what", "is"), ("what", "are"), ("what", "do"), ("what", "did"), ("what", "you"),
    ("what", "about"), ("what", "time"), ("where", "is"), ("where", "are"),
    ("when", "i"), ("when", "you"), ("when", "it"), ("when", "we"),
    ("can", "you"), ("can", "i"), ("can", "we"), ("can", "type"), ("can", "see"),
    ("can", "do"), ("can", "get"), ("can", "make"), ("can", "use"), ("can", "be"),
    ("do", "you"), ("did", "you"), ("are", "you"), ("will", "you"), ("would", "you"),
    ("could", "you"), ("have", "you"), ("don't", "know"), ("don't", "think"),
    ("don't", "want"), ("don't", "have"), ("don't", "need"), ("can't", "wait"),
    # Everyday idioms & typing/demo phrases
    ("going", "to"), ("want", "to"), ("need", "to"), ("have", "to"), ("has", "to"),
    ("trying", "to"), ("used", "to"), ("able", "to"), ("ready", "to"), ("supposed", "to"),
    ("right", "now"), ("just", "now"), ("so", "much"), ("so", "good"), ("so", "fast"),
    ("so", "far"), ("so", "cool"), ("so", "nice"), ("very", "good"), ("very", "fast"),
    ("very", "well"), ("pretty", "good"), ("pretty", "well"), ("pretty", "fast"),
    ("pretty", "cool"), ("looks", "like"), ("looks", "good"), ("looks", "great"),
    ("feels", "like"), ("feels", "good"), ("feels", "great"), ("works", "great"),
    ("works", "well"), ("works", "so"), ("works", "now"), ("way", "better"),
    ("much", "better"), ("much", "faster"), ("much", "more"), ("more", "than"),
    ("less", "than"), ("other", "than"), ("as", "well"), ("out", "of"),
    ("one", "of"), ("some", "of"), ("most", "of"), ("part", "of"), ("kind", "of"),
    ("sort", "of"), ("lots", "of"), ("a", "bit"), ("not", "sure"), ("make", "sure"),
    ("let", "me"), ("let", "us"), ("tell", "me"), ("give", "me"), ("show", "me"),
    ("send", "me"), ("come", "on"), ("hold", "on"), ("hang", "on"), ("go", "ahead"),
    ("good", "morning"), ("good", "night"), ("good", "luck"), ("good", "idea"),
    ("thanks", "for"), ("thank", "you"), ("no", "problem"), ("of", "course"),
    ("by", "the"), ("at", "all"), ("if", "you"), ("if", "i"), ("if", "it"),
    ("but", "i"), ("but", "it"), ("type", "on"), ("type", "fast"), ("fat", "finger"),
    ("e", "ink"), ("real", "time"), ("the", "quick"), ("quick", "brown"),
    ("brown", "fox"), ("the", "screen"), ("the", "keyboard"), ("on", "eink"),
]


def main():
    sys_words = set()
    for line in SYS_DICT.read_text().splitlines():
        w = line.strip()
        if w.isalpha() and w.islower() and 2 <= len(w) <= 13:
            sys_words.add(w)
    extra_set = set(EXTRA_WORDS)

    def is_real_word(w: str) -> bool:
        if len(w) < 2 or len(w) > 13 or w in STOP_JUNK:
            return False
        if len(w) == 2:
            return w in VALID_SHORT_2
        if len(w) == 3:
            return w in REAL_3_ALLOW or w in extra_set
        if w in extra_set or w in sys_words:
            return True
        # Regular English inflections of valid stems
        for suf in ("s", "es", "ed", "d", "ing", "er", "est", "ly", "ies", "ied", "ers", "ings", "ness", "ment"):
            if w.endswith(suf) and len(w) > len(suf) + 2:
                stem = w[: -len(suf)]
                if stem in sys_words or (stem + "e") in sys_words or (stem + "y") in sys_words:
                    return True
                if len(stem) >= 2 and stem[-1] == stem[-2] and stem[:-1] in sys_words:
                    return True
        return False

    # Load OpenSubtitles conversational frequencies
    word_score: dict[str, float] = {}
    if SUBS_PATH.exists():
        for line in SUBS_PATH.read_text().splitlines():
            parts = line.split()
            if len(parts) < 2:
                continue
            w = parts[0].strip().lower()
            if not w.isalpha():
                continue
            cnt = int(parts[1])
            if w in ("a", "i") or is_real_word(w):
                word_score[w] = word_score.get(w, 0.0) + float(cnt)

    # Blend Google 10k web/tech frequency so modern work/tech words rank strongly
    if GOOGLE_PATH.exists():
        gwords = [l.strip().lower() for l in GOOGLE_PATH.read_text().splitlines() if l.strip().isalpha()]
        for idx, w in enumerate(gwords):
            if w in ("a", "i") or is_real_word(w):
                # Synthetic Zipf count matching OpenSubtitles scale (~12M / (rank + 2)^1.05)
                synth = 6_000_000.0 / ((idx + 3.0) ** 1.05)
                word_score[w] = word_score.get(w, 0.0) + synth

    # Ensure all curated conversational & tech words have a solid floor count
    for w in EXTRA_WORDS:
        if 2 <= len(w) <= 13 and w.isalpha():
            word_score[w] = max(word_score.get(w, 0.0), 45_000.0)

    # Ensure single-letter valid words ("a", "i") are at top
    word_score["i"] = max(word_score.get("i", 0.0), 30_000_000.0)
    word_score["a"] = max(word_score.get("a", 0.0), 20_000_000.0)

    # Sort descending by blended frequency and keep top 13,500 words
    ranked = sorted(word_score.items(), key=lambda kv: -kv[1])[:13500]

    # Convert counts to true Zipfian negative log-frequency tier (0..255):
    # tier = 0 for top word ("you"/"the"/"i"), ~255 for rarest included word.
    max_log = math.log(ranked[0][1] + 1.0)
    min_log = math.log(ranked[-1][1] + 1.0)
    span = max(0.001, max_log - min_log)

    by_len = {L: [] for L in range(1, 14)}
    for w, sc in ranked:
        lg = math.log(sc + 1.0)
        tier = int(round((max_log - lg) / span * 255.0))
        tier = max(0, min(255, tier))
        by_len[len(w)].append((w, tier))

    total_words = len(ranked)
    lines = [
        "#pragma once",
        f"/* Auto-generated by tools/gen_ios_dict.py: {total_words} conversational English words + bigrams. */",
        "#include <stdint.h>",
        "",
        "#define IOS_DICT_MAX_LEN 13",
        "",
    ]

    blob = bytearray()
    tiers = bytearray()
    bucket_off = [0] * 15
    bucket_cnt = [0] * 15

    for L in range(1, 14):
        bucket_off[L] = len(tiers)
        bucket_cnt[L] = len(by_len[L])
        for w, tier in by_len[L]:
            blob.extend(w.encode("ascii"))
            tiers.append(tier)

    blob_off = [0] * 15
    cur = 0
    for L in range(1, 14):
        blob_off[L] = cur
        cur += bucket_cnt[L] * L

    lines.append(f"static const uint16_t ios_dict_cnt[15] = {{{','.join(str(x) for x in bucket_cnt)}}};")
    lines.append(f"static const uint32_t ios_dict_blob_off[15] = {{{','.join(str(x) for x in blob_off)}}};")
    lines.append(f"static const uint16_t ios_dict_tier_off[15] = {{{','.join(str(x) for x in bucket_off)}}};")
    lines.append(f"static const char ios_dict_blob[{len(blob)}] = {{")
    for i in range(0, len(blob), 24):
        chunk = ",".join(str(b) for b in blob[i : i + 24])
        lines.append(f"    {chunk},")
    lines.append("};")
    lines.append(f"static const uint8_t ios_dict_tier[{len(tiers)}] = {{")
    for i in range(0, len(tiers), 24):
        chunk = ",".join(str(b) for b in tiers[i : i + 24])
        lines.append(f"    {chunk},")
    lines.append("};")

    cmap = [(a, b) for a, b in CONTRACTIONS if a != b]
    lines.append("")
    lines.append("typedef struct { const char *raw; const char *fixed; } ios_contraction_t;")
    lines.append(f"static const ios_contraction_t ios_dict_contractions[{len(cmap)}] = {{")
    for raw, fixed in cmap:
        lines.append(f'    {{"{raw}", "{fixed}"}},')
    lines.append("};")
    lines.append(f"#define IOS_DICT_CONTRACTION_CNT {len(cmap)}")

    # Deduplicate bigrams while preserving order
    seen_bg = set()
    uniq_bg = []
    for a, b in BIGRAMS:
        if (a, b) not in seen_bg:
            seen_bg.add((a, b))
            uniq_bg.append((a, b))
    lines.append("")
    lines.append("typedef struct { const char *prev; const char *next; } ios_bigram_t;")
    lines.append(f"static const ios_bigram_t ios_dict_bigrams[{len(uniq_bg)}] = {{")
    for a, b in uniq_bg:
        lines.append(f'    {{"{a}", "{b}"}},')
    lines.append("};")
    lines.append(f"#define IOS_DICT_BIGRAM_CNT {len(uniq_bg)}")
    lines.append("")

    OUT_PATH.write_text("\n".join(lines))
    print(
        f"Wrote {OUT_PATH}: {total_words} words ({bucket_cnt[3]} 3-letter), "
        f"bigrams={len(uniq_bg)}, blob={len(blob)}B, tiers={len(tiers)}B, total={len(blob)+len(tiers)}B"
    )
    # Sanity print sample Zipf tiers
    tier_map = {w: t for L in range(1, 14) for w, t in by_len[L]}
    for sample in ("the", "you", "how", "see", "can", "this", "type", "fast", "fat", "keyboard", "pebble", "fingering"):
        print(f"  {sample:12s}: tier={tier_map.get(sample, 'MISSING')}")


if __name__ == "__main__":
    main()
