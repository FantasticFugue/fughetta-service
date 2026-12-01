export module mnemonic;
import std;
import number;

// Names the service assigns to worldlines and scope locks: three words of the BIP-39 English list joined by hyphens, 33 bits per name.
// Words are easier to copy correctly than hex, and a mistyped name is answered with the closest existing one.
export namespace mnemonic {
inline constexpr std::array<std::string_view, 2048> words{
    "abandon",  "ability",  "able",     "about",    "above",    "absent",   "absorb",   "abstract", "absurd",   "abuse",    "access",   "accident", "account",
    "accuse",   "achieve",  "acid",     "acoustic", "acquire",  "across",   "act",      "action",   "actor",    "actress",  "actual",   "adapt",    "add",
    "addict",   "address",  "adjust",   "admit",    "adult",    "advance",  "advice",   "aerobic",  "affair",   "afford",   "afraid",   "again",    "age",
    "agent",    "agree",    "ahead",    "aim",      "air",      "airport",  "aisle",    "alarm",    "album",    "alcohol",  "alert",    "alien",    "all",
    "alley",    "allow",    "almost",   "alone",    "alpha",    "already",  "also",     "alter",    "always",   "amateur",  "amazing",  "among",    "amount",
    "amused",   "analyst",  "anchor",   "ancient",  "anger",    "angle",    "angry",    "animal",   "ankle",    "announce", "annual",   "another",  "answer",
    "antenna",  "antique",  "anxiety",  "any",      "apart",    "apology",  "appear",   "apple",    "approve",  "april",    "arch",     "arctic",   "area",
    "arena",    "argue",    "arm",      "armed",    "armor",    "army",     "around",   "arrange",  "arrest",   "arrive",   "arrow",    "art",      "artefact",
    "artist",   "artwork",  "ask",      "aspect",   "assault",  "asset",    "assist",   "assume",   "asthma",   "athlete",  "atom",     "attack",   "attend",
    "attitude", "attract",  "auction",  "audit",    "august",   "aunt",     "author",   "auto",     "autumn",   "average",  "avocado",  "avoid",    "awake",
    "aware",    "away",     "awesome",  "awful",    "awkward",  "axis",     "baby",     "bachelor", "bacon",    "badge",    "bag",      "balance",  "balcony",
    "ball",     "bamboo",   "banana",   "banner",   "bar",      "barely",   "bargain",  "barrel",   "base",     "basic",    "basket",   "battle",   "beach",
    "bean",     "beauty",   "because",  "become",   "beef",     "before",   "begin",    "behave",   "behind",   "believe",  "below",    "belt",     "bench",
    "benefit",  "best",     "betray",   "better",   "between",  "beyond",   "bicycle",  "bid",      "bike",     "bind",     "biology",  "bird",     "birth",
    "bitter",   "black",    "blade",    "blame",    "blanket",  "blast",    "bleak",    "bless",    "blind",    "blood",    "blossom",  "blouse",   "blue",
    "blur",     "blush",    "board",    "boat",     "body",     "boil",     "bomb",     "bone",     "bonus",    "book",     "boost",    "border",   "boring",
    "borrow",   "boss",     "bottom",   "bounce",   "box",      "boy",      "bracket",  "brain",    "brand",    "brass",    "brave",    "bread",    "breeze",
    "brick",    "bridge",   "brief",    "bright",   "bring",    "brisk",    "broccoli", "broken",   "bronze",   "broom",    "brother",  "brown",    "brush",
    "bubble",   "buddy",    "budget",   "buffalo",  "build",    "bulb",     "bulk",     "bullet",   "bundle",   "bunker",   "burden",   "burger",   "burst",
    "bus",      "business", "busy",     "butter",   "buyer",    "buzz",     "cabbage",  "cabin",    "cable",    "cactus",   "cage",     "cake",     "call",
    "calm",     "camera",   "camp",     "can",      "canal",    "cancel",   "candy",    "cannon",   "canoe",    "canvas",   "canyon",   "capable",  "capital",
    "captain",  "car",      "carbon",   "card",     "cargo",    "carpet",   "carry",    "cart",     "case",     "cash",     "casino",   "castle",   "casual",
    "cat",      "catalog",  "catch",    "category", "cattle",   "caught",   "cause",    "caution",  "cave",     "ceiling",  "celery",   "cement",   "census",
    "century",  "cereal",   "certain",  "chair",    "chalk",    "champion", "change",   "chaos",    "chapter",  "charge",   "chase",    "chat",     "cheap",
    "check",    "cheese",   "chef",     "cherry",   "chest",    "chicken",  "chief",    "child",    "chimney",  "choice",   "choose",   "chronic",  "chuckle",
    "chunk",    "churn",    "cigar",    "cinnamon", "circle",   "citizen",  "city",     "civil",    "claim",    "clap",     "clarify",  "claw",     "clay",
    "clean",    "clerk",    "clever",   "click",    "client",   "cliff",    "climb",    "clinic",   "clip",     "clock",    "clog",     "close",    "cloth",
    "cloud",    "clown",    "club",     "clump",    "cluster",  "clutch",   "coach",    "coast",    "coconut",  "code",     "coffee",   "coil",     "coin",
    "collect",  "color",    "column",   "combine",  "come",     "comfort",  "comic",    "common",   "company",  "concert",  "conduct",  "confirm",  "congress",
    "connect",  "consider", "control",  "convince", "cook",     "cool",     "copper",   "copy",     "coral",    "core",     "corn",     "correct",  "cost",
    "cotton",   "couch",    "country",  "couple",   "course",   "cousin",   "cover",    "coyote",   "crack",    "cradle",   "craft",    "cram",     "crane",
    "crash",    "crater",   "crawl",    "crazy",    "cream",    "credit",   "creek",    "crew",     "cricket",  "crime",    "crisp",    "critic",   "crop",
    "cross",    "crouch",   "crowd",    "crucial",  "cruel",    "cruise",   "crumble",  "crunch",   "crush",    "cry",      "crystal",  "cube",     "culture",
    "cup",      "cupboard", "curious",  "current",  "curtain",  "curve",    "cushion",  "custom",   "cute",     "cycle",    "dad",      "damage",   "damp",
    "dance",    "danger",   "daring",   "dash",     "daughter", "dawn",     "day",      "deal",     "debate",   "debris",   "decade",   "december", "decide",
    "decline",  "decorate", "decrease", "deer",     "defense",  "define",   "defy",     "degree",   "delay",    "deliver",  "demand",   "demise",   "denial",
    "dentist",  "deny",     "depart",   "depend",   "deposit",  "depth",    "deputy",   "derive",   "describe", "desert",   "design",   "desk",     "despair",
    "destroy",  "detail",   "detect",   "develop",  "device",   "devote",   "diagram",  "dial",     "diamond",  "diary",    "dice",     "diesel",   "diet",
    "differ",   "digital",  "dignity",  "dilemma",  "dinner",   "dinosaur", "direct",   "dirt",     "disagree", "discover", "disease",  "dish",     "dismiss",
    "disorder", "display",  "distance", "divert",   "divide",   "divorce",  "dizzy",    "doctor",   "document", "dog",      "doll",     "dolphin",  "domain",
    "donate",   "donkey",   "donor",    "door",     "dose",     "double",   "dove",     "draft",    "dragon",   "drama",    "drastic",  "draw",     "dream",
    "dress",    "drift",    "drill",    "drink",    "drip",     "drive",    "drop",     "drum",     "dry",      "duck",     "dumb",     "dune",     "during",
    "dust",     "dutch",    "duty",     "dwarf",    "dynamic",  "eager",    "eagle",    "early",    "earn",     "earth",    "easily",   "east",     "easy",
    "echo",     "ecology",  "economy",  "edge",     "edit",     "educate",  "effort",   "egg",      "eight",    "either",   "elbow",    "elder",    "electric",
    "elegant",  "element",  "elephant", "elevator", "elite",    "else",     "embark",   "embody",   "embrace",  "emerge",   "emotion",  "employ",   "empower",
    "empty",    "enable",   "enact",    "end",      "endless",  "endorse",  "enemy",    "energy",   "enforce",  "engage",   "engine",   "enhance",  "enjoy",
    "enlist",   "enough",   "enrich",   "enroll",   "ensure",   "enter",    "entire",   "entry",    "envelope", "episode",  "equal",    "equip",    "era",
    "erase",    "erode",    "erosion",  "error",    "erupt",    "escape",   "essay",    "essence",  "estate",   "eternal",  "ethics",   "evidence", "evil",
    "evoke",    "evolve",   "exact",    "example",  "excess",   "exchange", "excite",   "exclude",  "excuse",   "execute",  "exercise", "exhaust",  "exhibit",
    "exile",    "exist",    "exit",     "exotic",   "expand",   "expect",   "expire",   "explain",  "expose",   "express",  "extend",   "extra",    "eye",
    "eyebrow",  "fabric",   "face",     "faculty",  "fade",     "faint",    "faith",    "fall",     "false",    "fame",     "family",   "famous",   "fan",
    "fancy",    "fantasy",  "farm",     "fashion",  "fat",      "fatal",    "father",   "fatigue",  "fault",    "favorite", "feature",  "february", "federal",
    "fee",      "feed",     "feel",     "female",   "fence",    "festival", "fetch",    "fever",    "few",      "fiber",    "fiction",  "field",    "figure",
    "file",     "film",     "filter",   "final",    "find",     "fine",     "finger",   "finish",   "fire",     "firm",     "first",    "fiscal",   "fish",
    "fit",      "fitness",  "fix",      "flag",     "flame",    "flash",    "flat",     "flavor",   "flee",     "flight",   "flip",     "float",    "flock",
    "floor",    "flower",   "fluid",    "flush",    "fly",      "foam",     "focus",    "fog",      "foil",     "fold",     "follow",   "food",     "foot",
    "force",    "forest",   "forget",   "fork",     "fortune",  "forum",    "forward",  "fossil",   "foster",   "found",    "fox",      "fragile",  "frame",
    "frequent", "fresh",    "friend",   "fringe",   "frog",     "front",    "frost",    "frown",    "frozen",   "fruit",    "fuel",     "fun",      "funny",
    "furnace",  "fury",     "future",   "gadget",   "gain",     "galaxy",   "gallery",  "game",     "gap",      "garage",   "garbage",  "garden",   "garlic",
    "garment",  "gas",      "gasp",     "gate",     "gather",   "gauge",    "gaze",     "general",  "genius",   "genre",    "gentle",   "genuine",  "gesture",
    "ghost",    "giant",    "gift",     "giggle",   "ginger",   "giraffe",  "girl",     "give",     "glad",     "glance",   "glare",    "glass",    "glide",
    "glimpse",  "globe",    "gloom",    "glory",    "glove",    "glow",     "glue",     "goat",     "goddess",  "gold",     "good",     "goose",    "gorilla",
    "gospel",   "gossip",   "govern",   "gown",     "grab",     "grace",    "grain",    "grant",    "grape",    "grass",    "gravity",  "great",    "green",
    "grid",     "grief",    "grit",     "grocery",  "group",    "grow",     "grunt",    "guard",    "guess",    "guide",    "guilt",    "guitar",   "gun",
    "gym",      "habit",    "hair",     "half",     "hammer",   "hamster",  "hand",     "happy",    "harbor",   "hard",     "harsh",    "harvest",  "hat",
    "have",     "hawk",     "hazard",   "head",     "health",   "heart",    "heavy",    "hedgehog", "height",   "hello",    "helmet",   "help",     "hen",
    "hero",     "hidden",   "high",     "hill",     "hint",     "hip",      "hire",     "history",  "hobby",    "hockey",   "hold",     "hole",     "holiday",
    "hollow",   "home",     "honey",    "hood",     "hope",     "horn",     "horror",   "horse",    "hospital", "host",     "hotel",    "hour",     "hover",
    "hub",      "huge",     "human",    "humble",   "humor",    "hundred",  "hungry",   "hunt",     "hurdle",   "hurry",    "hurt",     "husband",  "hybrid",
    "ice",      "icon",     "idea",     "identify", "idle",     "ignore",   "ill",      "illegal",  "illness",  "image",    "imitate",  "immense",  "immune",
    "impact",   "impose",   "improve",  "impulse",  "inch",     "include",  "income",   "increase", "index",    "indicate", "indoor",   "industry", "infant",
    "inflict",  "inform",   "inhale",   "inherit",  "initial",  "inject",   "injury",   "inmate",   "inner",    "innocent", "input",    "inquiry",  "insane",
    "insect",   "inside",   "inspire",  "install",  "intact",   "interest", "into",     "invest",   "invite",   "involve",  "iron",     "island",   "isolate",
    "issue",    "item",     "ivory",    "jacket",   "jaguar",   "jar",      "jazz",     "jealous",  "jeans",    "jelly",    "jewel",    "job",      "join",
    "joke",     "journey",  "joy",      "judge",    "juice",    "jump",     "jungle",   "junior",   "junk",     "just",     "kangaroo", "keen",     "keep",
    "ketchup",  "key",      "kick",     "kid",      "kidney",   "kind",     "kingdom",  "kiss",     "kit",      "kitchen",  "kite",     "kitten",   "kiwi",
    "knee",     "knife",    "knock",    "know",     "lab",      "label",    "labor",    "ladder",   "lady",     "lake",     "lamp",     "language", "laptop",
    "large",    "later",    "latin",    "laugh",    "laundry",  "lava",     "law",      "lawn",     "lawsuit",  "layer",    "lazy",     "leader",   "leaf",
    "learn",    "leave",    "lecture",  "left",     "leg",      "legal",    "legend",   "leisure",  "lemon",    "lend",     "length",   "lens",     "leopard",
    "lesson",   "letter",   "level",    "liar",     "liberty",  "library",  "license",  "life",     "lift",     "light",    "like",     "limb",     "limit",
    "link",     "lion",     "liquid",   "list",     "little",   "live",     "lizard",   "load",     "loan",     "lobster",  "local",    "lock",     "logic",
    "lonely",   "long",     "loop",     "lottery",  "loud",     "lounge",   "love",     "loyal",    "lucky",    "luggage",  "lumber",   "lunar",    "lunch",
    "luxury",   "lyrics",   "machine",  "mad",      "magic",    "magnet",   "maid",     "mail",     "main",     "major",    "make",     "mammal",   "man",
    "manage",   "mandate",  "mango",    "mansion",  "manual",   "maple",    "marble",   "march",    "margin",   "marine",   "market",   "marriage", "mask",
    "mass",     "master",   "match",    "material", "math",     "matrix",   "matter",   "maximum",  "maze",     "meadow",   "mean",     "measure",  "meat",
    "mechanic", "medal",    "media",    "melody",   "melt",     "member",   "memory",   "mention",  "menu",     "mercy",    "merge",    "merit",    "merry",
    "mesh",     "message",  "metal",    "method",   "middle",   "midnight", "milk",     "million",  "mimic",    "mind",     "minimum",  "minor",    "minute",
    "miracle",  "mirror",   "misery",   "miss",     "mistake",  "mix",      "mixed",    "mixture",  "mobile",   "model",    "modify",   "mom",      "moment",
    "monitor",  "monkey",   "monster",  "month",    "moon",     "moral",    "more",     "morning",  "mosquito", "mother",   "motion",   "motor",    "mountain",
    "mouse",    "move",     "movie",    "much",     "muffin",   "mule",     "multiply", "muscle",   "museum",   "mushroom", "music",    "must",     "mutual",
    "myself",   "mystery",  "myth",     "naive",    "name",     "napkin",   "narrow",   "nasty",    "nation",   "nature",   "near",     "neck",     "need",
    "negative", "neglect",  "neither",  "nephew",   "nerve",    "nest",     "net",      "network",  "neutral",  "never",    "news",     "next",     "nice",
    "night",    "noble",    "noise",    "nominee",  "noodle",   "normal",   "north",    "nose",     "notable",  "note",     "nothing",  "notice",   "novel",
    "now",      "nuclear",  "number",   "nurse",    "nut",      "oak",      "obey",     "object",   "oblige",   "obscure",  "observe",  "obtain",   "obvious",
    "occur",    "ocean",    "october",  "odor",     "off",      "offer",    "office",   "often",    "oil",      "okay",     "old",      "olive",    "olympic",
    "omit",     "once",     "one",      "onion",    "online",   "only",     "open",     "opera",    "opinion",  "oppose",   "option",   "orange",   "orbit",
    "orchard",  "order",    "ordinary", "organ",    "orient",   "original", "orphan",   "ostrich",  "other",    "outdoor",  "outer",    "output",   "outside",
    "oval",     "oven",     "over",     "own",      "owner",    "oxygen",   "oyster",   "ozone",    "pact",     "paddle",   "page",     "pair",     "palace",
    "palm",     "panda",    "panel",    "panic",    "panther",  "paper",    "parade",   "parent",   "park",     "parrot",   "party",    "pass",     "patch",
    "path",     "patient",  "patrol",   "pattern",  "pause",    "pave",     "payment",  "peace",    "peanut",   "pear",     "peasant",  "pelican",  "pen",
    "penalty",  "pencil",   "people",   "pepper",   "perfect",  "permit",   "person",   "pet",      "phone",    "photo",    "phrase",   "physical", "piano",
    "picnic",   "picture",  "piece",    "pig",      "pigeon",   "pill",     "pilot",    "pink",     "pioneer",  "pipe",     "pistol",   "pitch",    "pizza",
    "place",    "planet",   "plastic",  "plate",    "play",     "please",   "pledge",   "pluck",    "plug",     "plunge",   "poem",     "poet",     "point",
    "polar",    "pole",     "police",   "pond",     "pony",     "pool",     "popular",  "portion",  "position", "possible", "post",     "potato",   "pottery",
    "poverty",  "powder",   "power",    "practice", "praise",   "predict",  "prefer",   "prepare",  "present",  "pretty",   "prevent",  "price",    "pride",
    "primary",  "print",    "priority", "prison",   "private",  "prize",    "problem",  "process",  "produce",  "profit",   "program",  "project",  "promote",
    "proof",    "property", "prosper",  "protect",  "proud",    "provide",  "public",   "pudding",  "pull",     "pulp",     "pulse",    "pumpkin",  "punch",
    "pupil",    "puppy",    "purchase", "purity",   "purpose",  "purse",    "push",     "put",      "puzzle",   "pyramid",  "quality",  "quantum",  "quarter",
    "question", "quick",    "quit",     "quiz",     "quote",    "rabbit",   "raccoon",  "race",     "rack",     "radar",    "radio",    "rail",     "rain",
    "raise",    "rally",    "ramp",     "ranch",    "random",   "range",    "rapid",    "rare",     "rate",     "rather",   "raven",    "raw",      "razor",
    "ready",    "real",     "reason",   "rebel",    "rebuild",  "recall",   "receive",  "recipe",   "record",   "recycle",  "reduce",   "reflect",  "reform",
    "refuse",   "region",   "regret",   "regular",  "reject",   "relax",    "release",  "relief",   "rely",     "remain",   "remember", "remind",   "remove",
    "render",   "renew",    "rent",     "reopen",   "repair",   "repeat",   "replace",  "report",   "require",  "rescue",   "resemble", "resist",   "resource",
    "response", "result",   "retire",   "retreat",  "return",   "reunion",  "reveal",   "review",   "reward",   "rhythm",   "rib",      "ribbon",   "rice",
    "rich",     "ride",     "ridge",    "rifle",    "right",    "rigid",    "ring",     "riot",     "ripple",   "risk",     "ritual",   "rival",    "river",
    "road",     "roast",    "robot",    "robust",   "rocket",   "romance",  "roof",     "rookie",   "room",     "rose",     "rotate",   "rough",    "round",
    "route",    "royal",    "rubber",   "rude",     "rug",      "rule",     "run",      "runway",   "rural",    "sad",      "saddle",   "sadness",  "safe",
    "sail",     "salad",    "salmon",   "salon",    "salt",     "salute",   "same",     "sample",   "sand",     "satisfy",  "satoshi",  "sauce",    "sausage",
    "save",     "say",      "scale",    "scan",     "scare",    "scatter",  "scene",    "scheme",   "school",   "science",  "scissors", "scorpion", "scout",
    "scrap",    "screen",   "script",   "scrub",    "sea",      "search",   "season",   "seat",     "second",   "secret",   "section",  "security", "seed",
    "seek",     "segment",  "select",   "sell",     "seminar",  "senior",   "sense",    "sentence", "series",   "service",  "session",  "settle",   "setup",
    "seven",    "shadow",   "shaft",    "shallow",  "share",    "shed",     "shell",    "sheriff",  "shield",   "shift",    "shine",    "ship",     "shiver",
    "shock",    "shoe",     "shoot",    "shop",     "short",    "shoulder", "shove",    "shrimp",   "shrug",    "shuffle",  "shy",      "sibling",  "sick",
    "side",     "siege",    "sight",    "sign",     "silent",   "silk",     "silly",    "silver",   "similar",  "simple",   "since",    "sing",     "siren",
    "sister",   "situate",  "six",      "size",     "skate",    "sketch",   "ski",      "skill",    "skin",     "skirt",    "skull",    "slab",     "slam",
    "sleep",    "slender",  "slice",    "slide",    "slight",   "slim",     "slogan",   "slot",     "slow",     "slush",    "small",    "smart",    "smile",
    "smoke",    "smooth",   "snack",    "snake",    "snap",     "sniff",    "snow",     "soap",     "soccer",   "social",   "sock",     "soda",     "soft",
    "solar",    "soldier",  "solid",    "solution", "solve",    "someone",  "song",     "soon",     "sorry",    "sort",     "soul",     "sound",    "soup",
    "source",   "south",    "space",    "spare",    "spatial",  "spawn",    "speak",    "special",  "speed",    "spell",    "spend",    "sphere",   "spice",
    "spider",   "spike",    "spin",     "spirit",   "split",    "spoil",    "sponsor",  "spoon",    "sport",    "spot",     "spray",    "spread",   "spring",
    "spy",      "square",   "squeeze",  "squirrel", "stable",   "stadium",  "staff",    "stage",    "stairs",   "stamp",    "stand",    "start",    "state",
    "stay",     "steak",    "steel",    "stem",     "step",     "stereo",   "stick",    "still",    "sting",    "stock",    "stomach",  "stone",    "stool",
    "story",    "stove",    "strategy", "street",   "strike",   "strong",   "struggle", "student",  "stuff",    "stumble",  "style",    "subject",  "submit",
    "subway",   "success",  "such",     "sudden",   "suffer",   "sugar",    "suggest",  "suit",     "summer",   "sun",      "sunny",    "sunset",   "super",
    "supply",   "supreme",  "sure",     "surface",  "surge",    "surprise", "surround", "survey",   "suspect",  "sustain",  "swallow",  "swamp",    "swap",
    "swarm",    "swear",    "sweet",    "swift",    "swim",     "swing",    "switch",   "sword",    "symbol",   "symptom",  "syrup",    "system",   "table",
    "tackle",   "tag",      "tail",     "talent",   "talk",     "tank",     "tape",     "target",   "task",     "taste",    "tattoo",   "taxi",     "teach",
    "team",     "tell",     "ten",      "tenant",   "tennis",   "tent",     "term",     "test",     "text",     "thank",    "that",     "theme",    "then",
    "theory",   "there",    "they",     "thing",    "this",     "thought",  "three",    "thrive",   "throw",    "thumb",    "thunder",  "ticket",   "tide",
    "tiger",    "tilt",     "timber",   "time",     "tiny",     "tip",      "tired",    "tissue",   "title",    "toast",    "tobacco",  "today",    "toddler",
    "toe",      "together", "toilet",   "token",    "tomato",   "tomorrow", "tone",     "tongue",   "tonight",  "tool",     "tooth",    "top",      "topic",
    "topple",   "torch",    "tornado",  "tortoise", "toss",     "total",    "tourist",  "toward",   "tower",    "town",     "toy",      "track",    "trade",
    "traffic",  "tragic",   "train",    "transfer", "trap",     "trash",    "travel",   "tray",     "treat",    "tree",     "trend",    "trial",    "tribe",
    "trick",    "trigger",  "trim",     "trip",     "trophy",   "trouble",  "truck",    "true",     "truly",    "trumpet",  "trust",    "truth",    "try",
    "tube",     "tuition",  "tumble",   "tuna",     "tunnel",   "turkey",   "turn",     "turtle",   "twelve",   "twenty",   "twice",    "twin",     "twist",
    "two",      "type",     "typical",  "ugly",     "umbrella", "unable",   "unaware",  "uncle",    "uncover",  "under",    "undo",     "unfair",   "unfold",
    "unhappy",  "uniform",  "unique",   "unit",     "universe", "unknown",  "unlock",   "until",    "unusual",  "unveil",   "update",   "upgrade",  "uphold",
    "upon",     "upper",    "upset",    "urban",    "urge",     "usage",    "use",      "used",     "useful",   "useless",  "usual",    "utility",  "vacant",
    "vacuum",   "vague",    "valid",    "valley",   "valve",    "van",      "vanish",   "vapor",    "various",  "vast",     "vault",    "vehicle",  "velvet",
    "vendor",   "venture",  "venue",    "verb",     "verify",   "version",  "very",     "vessel",   "veteran",  "viable",   "vibrant",  "vicious",  "victory",
    "video",    "view",     "village",  "vintage",  "violin",   "virtual",  "virus",    "visa",     "visit",    "visual",   "vital",    "vivid",    "vocal",
    "voice",    "void",     "volcano",  "volume",   "vote",     "voyage",   "wage",     "wagon",    "wait",     "walk",     "wall",     "walnut",   "want",
    "warfare",  "warm",     "warrior",  "wash",     "wasp",     "waste",    "water",    "wave",     "way",      "wealth",   "weapon",   "wear",     "weasel",
    "weather",  "web",      "wedding",  "weekend",  "weird",    "welcome",  "west",     "wet",      "whale",    "what",     "wheat",    "wheel",    "when",
    "where",    "whip",     "whisper",  "wide",     "width",    "wife",     "wild",     "will",     "win",      "window",   "wine",     "wing",     "wink",
    "winner",   "winter",   "wire",     "wisdom",   "wise",     "wish",     "witness",  "wolf",     "woman",    "wonder",   "wood",     "wool",     "word",
    "work",     "world",    "worry",    "worth",    "wrap",     "wreck",    "wrestle",  "wrist",    "write",    "wrong",    "yard",     "year",     "yellow",
    "you",      "young",    "youth",    "zebra",    "zero",     "zone",     "zoo",
};

// The name drawn from a seed; callers derive the seed from an operation digest so a replay draws the same name.
inline auto phrase(std::uint64_t seed) -> std::string {
    std::string out;
    for (int i = 0; i < 3; ++i) {
        if (i)
            out += '-';
        out += words[(seed >> (11 * i)) & 2047];
    }
    return out;
}

// The name drawn from a hex digest, such as the hash of an operation ID.
inline auto phrase(std::string_view digest) -> std::string { return phrase(util::parse_number<std::uint64_t>(digest.substr(0, 16), 16).value_or(0)); }

// The seed a name was drawn from, so that phrase(*seed(name)) == name; nothing for a text that is not three listed words.
inline auto seed(std::string_view text) -> std::optional<std::uint64_t> {
    std::uint64_t out = 0;
    int count = 0;
    for (auto part : std::views::split(text, '-')) {
        const auto word = std::string_view{part.begin(), part.end()};
        const auto found = std::ranges::lower_bound(words, word);
        if (count == 3 || found == words.end() || *found != word)
            return std::nullopt;
        out |= static_cast<std::uint64_t>(found - words.begin()) << (11 * count++);
    }
    if (count != 3)
        return std::nullopt;
    return out;
}

namespace detail {
inline constexpr std::uint64_t name_bits = (std::uint64_t{1} << 33) - 1;
inline constexpr std::uint64_t spread = 0x9e3779b97f4a7c15;
// The inverse of spread modulo 2^64 by Newton's iteration; each step doubles the correct low bits, from three.
inline constexpr std::uint64_t gather = [] {
    std::uint64_t x = spread;
    for (int i = 0; i < 6; ++i)
        x *= 2 - spread * x;
    return x;
}();
static_assert(spread * gather == 1);
} // namespace detail

// The name of a counter value below 2^33: consecutive values draw unrelated names, and number_of gives the value back.
inline auto numbered(std::uint64_t value) -> std::string { return phrase((value * detail::spread) & detail::name_bits); }
inline auto number_of(std::string_view name) -> std::optional<std::uint64_t> {
    const auto drawn = seed(name);
    if (!drawn)
        return std::nullopt;
    return (*drawn * detail::gather) & detail::name_bits;
}

// Whether a text has the shape of an assigned name: three listed words joined by hyphens.
inline auto well_formed(std::string_view text) -> bool {
    int count = 0;
    for (auto part : std::views::split(text, '-')) {
        auto word = std::string_view{part.begin(), part.end()};
        if (!std::ranges::binary_search(words, word))
            return false;
        ++count;
    }
    return count == 3;
}

inline auto distance(std::string_view a, std::string_view b) -> std::size_t {
    std::vector<std::size_t> row(b.size() + 1);
    std::iota(row.begin(), row.end(), std::size_t{0});
    for (std::size_t i = 1; i <= a.size(); ++i) {
        auto diagonal = row[0];
        row[0] = i;
        for (std::size_t j = 1; j <= b.size(); ++j) {
            auto above = row[j];
            row[j] = std::min({row[j] + 1, row[j - 1] + 1, diagonal + (a[i - 1] == b[j - 1] ? 0 : 1)});
            diagonal = above;
        }
    }
    return row[b.size()];
}

// The known name closest to a mistyped one, when it is near enough to be the intended one.
template <std::ranges::input_range Names> auto nearest(std::string_view typed, const Names& known) -> std::optional<std::string> {
    std::optional<std::string> best;
    auto most = std::max<std::size_t>(2, typed.size() / 4);
    for (const auto& name : known) {
        auto d = distance(typed, name);
        if (d <= most) {
            most = d;
            best = std::string{name};
        }
    }
    return best;
}
} // namespace mnemonic
