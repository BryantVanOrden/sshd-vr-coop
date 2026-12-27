"""Who says a line. Order of trust (the `source` of each line):

  game    the message's third attribute byte: the game's own speaker name (009-SpeakerName.msbt, SNAME_%03d with index byte-2)
  window  the message window type: 2 = Fi's, 3 = Ghirahim's, 4 = Demise's window
  rule    the table below: message file + label prefix -> speaker (our reading of the text; to be checked by ear)
  flow    every named line of the same conversation flow (MSBF) has one and the same speaker
  actor   the character placed in a stage who starts the flow that reaches the line (actors.py); it also overrides 'rule' and 'flow'
  tic     speech habits in the text (the robots' "vrrm", "zrrt")
  -       not known

Names ending in "*" are a voice for a group (any Mogma, any robot...), not one character.
"""
import re

FI_WINDOWS = {2: 'Fi', 3: 'Ghirahim', 4: 'Demise'}

# (file prefix, label regex, speaker); first match wins. Only what the text makes clear.
RULES = [
    # narrower than the file rules below: each of these was read against its neighbours ('' = nobody is named, and the flow must not name one)
    ('100-', r'TW_11_1[35]$', 'Pipit'), ('102-', r'ZEL_06_(02a?|03|06|07b?|09|10|12(_01)?)$', 'Groose'),
    ('102-', r'ZEL_06_(04|08|13)$', 'Cawlin'), ('102-', r'ZEL_06_05$', 'Strich'), ('102-', r'ZEL_14_0[12]$', 'Narrator'),
    ('103-', r'Dai_01_01_2$', 'Horwell'), ('104-', r'RIV_02_0[1-4]$', 'Groose'), ('106-', r'DS_(7\d|8[01])(_\d+)?$', 'Bertie'),
    ('108-', r'SHINA_20(_\d+)?$', 'Horwell'), ('108-', r'SHINA_1[23](_\d+)?$', 'Owlan'), ('108-', r'SHINA_1[58](_\d+)?$', 'Horwell'),
    ('115-', r'TOWN2_(168|170|172|177|180)$', 'Karane'), ('115-', r'TOWN2_(17[4589]|18[45])$', 'Pipit'),
    ('115-', r'TOWN2_(169|171|173|176|199|207)$', 'Cawlin'),
    ('117-', r'BAR_(29|31)$|PAN_27_0[12]$', 'Kina'), ('118-', r'DOOR_00$', 'Narrator'),
    ('122-', r'TOWN4_04$', 'Peatrice'), ('122-', r'TOWN4_14_05$', 'Kukiel'), ('122-', r'TOWN4_15_0[13]$', ''),
    ('122-', r'TOWN4_21_0[13]$', 'Pipit'), ('122-', r'TOWN4_21_0[24]$', 'Karane'),
    ('123-', r'TOWN5_(57|84|105)$', 'Mallara'), ('123-', r'TOWN5_(3[789]|4\d)$', 'Peatrice'),
    ('251-', r'F_SAL_0[235]$', 'LD-301S Scrapper'), ('300-', r'MT_F1_MZ_16(_02)?$', 'Ledd'), ('303-', r'MT_F2_MOGUMA_0[56]$', 'Guld'),
    ('304-', r'MT_Mole2_(0[2-8]|1[0-46-9]|21)$', 'Silva'), ('304-', r'MT_Mole3_0[3-9]$', 'Plats'),
    ('351-', r'SAL351_(04|05|07|12)$', 'LD-301S Scrapper'), ('405-', r'DS_06_01$', 'LD-301N Skipper'),
    ('122-', r'TOWN4_23$', 'LD-301S Scrapper'), ('451-', r'SAL452', 'LD-301S Scrapper'), ('510-', r'HEI_SAL', 'LD-301S Scrapper'),   # the porter who is called for cargo
    ('501-', r'Inpa_(07|09|10|46|50|65)(_0\d)?$', 'Groose'),
    # members of a group the dialogue itself names (or the files' numbering follows)
    ('108-', r'SHINA_(01|02|03)', 'Horwell'), ('108-', r'SHINA_(0[89]|10|20)', 'Owlan'),   # "Instructor Horwell has found Mia"; "I am Owlan"
    ('104-', r'RIV', 'Cawlin'), ('117-', r'KOBUN', 'Strich'),                               # Groose's two: the second talks about bugs
    ('301-', r'MT_MZ', 'Ledd'), ('301-', r'MT_GH', 'Ghirahim'),                             # "It's me, Ledd!"; "my underlings"
    ('304-', r'MT_Mole4', 'Guld'), ('305-', r'MT_MOLE_(DEMO|HINT)', 'Plats'),               # "the name's Guld"; "Ol' Plats"
    ('204-', r'FR_F3_MJ1', 'Machi'), ('204-', r'FR_F3_MJ2', 'Oolo'), ('204-', r'FR_F3_MJ3', 'Lopsa'), ('204-', r'FR_F3_MJ4', 'Erla'),
    ('199-', r'Demo01_', 'Narrator'),
    ('006-', r'.', 'Fi'), ('101-', r'SP', 'Rupin'), ('102-', r'ZEL', 'Zelda'), ('103-', r'Dai', 'Gaepora'),
    ('105-', r'TERY', 'Beedle'), ('106-', r'DS_5', 'Bertie'), ('106-', r'DS', 'Luv'),
    ('107-', r'TO', 'Fi'), ('108-', r'SHINA', 'Academy instructor*'), ('109-', r'TAKE', 'Peater'),
    ('110-', r'DIV', 'Dodoh'), ('110-', r'SAL', 'LD-301S Scrapper'), ('111-', r'FTEL|AFTER', 'Sparrot'),
    ('112-', r'TRUST', 'Peatrice'), ('113-', r'RMST|JUNK', 'Gondo'), ('113-', r'SALBO', 'LD-301S Scrapper'),
    ('114-', r'FR', 'Fledge'), ('116-', r'INS|SUB', 'Strich'),
    ('117-', r'PUMP', 'Kina'), ('117-', r'BAR|MAS|PAN', 'Pumm'), ('117-', r'ELDMOG', 'Mogma*'), ('117-', r'SAL', 'LD-301S Scrapper'),
    ('118-', r'MOTHER', 'Wryna'), ('118-', r'COO', 'Kukiel'), ('118-', r'RIP', 'Jakamar'), ('118-', r'FOR', 'Sparrot'),
    ('118-', r'PRIEST', 'Owlan'), ('118-', r'SALBO', 'LD-301S Scrapper'),
    ('119-', r'CAP', 'Eagus'), ('120-', r'NUSHI', 'Levias'), ('121-', r'AKUM', 'Batreaux'),
    ('125-', r'D3', 'Fi'), ('150-', r'TW', 'Fi'),
    ('200-', r'F1_SWORD', 'Fi'), ('200-', r'F1_GORON', 'Gorko'), ('200-', r'F1_MJ1', 'Machi'), ('200-', r'F1_MJ2', 'Oolo'),
    ('200-', r'F1_MJ3', 'Lopsa'), ('200-', r'F1_MJ4', 'Erla'), ('200-', r'F1_MJ5', 'Bucha'),
    ('201-', r'FR_D1_SW|FR_BOSS_SW|FR_WATER', 'Fi'), ('201-', r'FR_D1_MG', 'Mogma*'), ('201-', r'FR_BOSS(END|_BATTLE)', 'Ghirahim'),
    ('203-', r'FR_F2_SW', 'Fi'), ('203-', r'FR_F2_DR', 'Faron'), ('203-', r'FR_F2_MJ0', 'Yerbal'), ('203-', r'FR_F2_MJ1', 'Machi'),
    ('203-', r'FR_F2_MJ2', 'Oolo'), ('203-', r'FR_F2_MJ3', 'Lopsa'), ('203-', r'FR_F2_MJ4', 'Erla'), ('203-', r'FR_F2_MJ5', 'Bucha'),
    ('203-', r'FR_F2_SJ|FR_F2_6', 'Parella*'), ('203-', r'FR_F2_SR', 'LD-301S Scrapper'),
    ('204-', r'FR_F3_MJ5', 'Bucha'), ('204-', r'FR_F3_MJ', 'Kikwi*'), ('204-', r'FR_F3_DR', 'Faron'), ('204-', r'FR_F3_SJ', 'Parella*'),
    ('204-', r'FR_F3_SWORD', 'Fi'), ('251-', r'F_SAL_MORY', 'Kikwi*'), ('251-', r'F_SAL', 'Fi'),
    ('300-', r'MT_F1_SWORD', 'Fi'), ('300-', r'MT_F1_MZ', 'Mogma*'), ('301-', r'MT_MZ|MT_GH', 'Mogma*'), ('301-', r'MT_MS', 'Fi'),
    ('302-', r'ANA', 'Tubert'), ('303-', r'MT_F2_SARUBO', 'LD-301S Scrapper'), ('303-', r'MT_F2_GORON', 'Gorko'),
    ('303-', r'MT_F2_MOGUMA', 'Mogma*'), ('303-', r'MT_F2_SWORD', 'Fi'), ('304-', r'MT_Mole', 'Mogma*'), ('304-', r'MT_BOSSEND', 'Ghirahim'),
    ('305-', r'MT_FIRE', 'Eldin'), ('305-', r'MT_MOLE|MT_CK', 'Mogma*'), ('305-', r'MT_F3_FAI', 'Fi'),
    ('400-', r'DS_SWORD', 'Fi'), ('400-', r'DS_GORO', 'Gorko'), ('400-', r'DS_ROBO', 'Ancient robot*'),
    ('402-', r'DS_(02|03|05|10|11|12|14|15|16|17|21|22|23|24)_', 'LD-301N Skipper'), ('402-', r'DS_5', None),
    ('404-', r'DS_F3', 'Fi'), ('404-', r'DF3_ROBO', 'Ancient robot*'), ('404-', r'DF4_GORON', 'Golo'),
    ('405-', r'DS', 'Ancient robot*'), ('406-', r'TROLLEY', 'Gortram'),
    ('460-', r'RAIRYU|BATTLE|SIREN|DF3', 'Lanayru'),
    ('500-', r'Bad', 'Groose'), ('500-', r'Sword', 'Fi'),
    ('501-', r'Inpa|Harp', 'The Old One'), ('501-', r'Bad', 'Groose'), ('501-', r'Fay', 'Fi'),
    ('502-', r'CFB_BAD', 'Groose'), ('502-', r'CFB_SWORD', 'Fi'), ('502-', r'CFB_GIRA', 'Ghirahim'), ('502-', r'CFB', 'Impa'),
    ('503-', r'N_GORO', 'Gorko'),
]
# Lines the game names nobody for, settled by reading them: (file prefix, label regex, speaker, why). Same precedence as RULES.
READ = [
    ('100-', r'TW_(02|07|14|15|22)(_|$)', 'Henya', 'the academy cook: barrels for the kitchen, soup, supper'),
    ('100-', r'TW_11_(1[2-6]|19)$', 'Fledge', 'cleaning the dining hall, apologises for being a coward'),
    ('100-', r'TW_11_(0[3-8]|10|1[78]|2[145])$', 'Pipit', 'calls himself ol\' Pipit, asked Fledge, urges him to tell'),
    ('100-', r'TW_16_0[45]$', 'Karane', 'the letter from Cawlin, "what will Pipit think"'),
    ('115-', r'TOWN2_(0[1-9]|1[0-6]|10a|3[2-5]|36a|3[78])$', 'Rupin', 'night treasure buyer: come to the shop tomorrow'),
    ('115-', r'TOWN2_(1[7-9]|2\d|3[0169]|4[234]|62|64|142|209|210)$', 'Strich', 'the night bug buyer (the insect collector of the academy)'),
    ('115-', r'TOWN2_(5\d(_\d+)?|6[0-3]|91|110)$', 'Bertie', 'the baby and its rattle'),
    ('115-', r'TOWN2_(6[7-9]|7\d|8\d|9[02]|103|19[02]|21[2-9])$', 'Fledge', 'training at night, asks for Stamina Potion'),
    ('115-', r'TOWN2_(9[3-7](_\d+)?|10[6-9](_\d+)?|115(_\d+)?|117(_\d+)?|14[34]|198|204(_\d+)?|22[246](_\d+)?)$', 'Parrow', 'the brother looking for his little sister'),
    ('115-', r'TOWN2_(98|99|10[0-2]|10[45]|11[1-468](_\d+)?|189|211|223|229|231)$', 'Orielle', 'the sister with the hurt bird'),
    ('115-', r'TOWN2_(12[1-7]|130|137|139|14[0156]|18[1678]|147|203a?|205|208|22[78]|230|233|235)$', 'Cawlin', 'the love letter he wants delivered, and after'),
    ('115-', r'TOWN2_(138|149|15\d(_\d+)?|20[026])$', 'Karane', 'asks about Pipit, receives the letter'),
    ('115-', r'TOWN2_(16[2-7](_\d+)?|191)$', 'Pipit', 'hears that Karane got a love letter'),
    ('115-', r'TOWN2_(119|12[089]|13[1-6]|201|220|221|225)$', 'Phoeni', "the hand in the stall (Fi: a ghost girl's hand)"),
    ('117-', r'P_A_0[2456]$', 'Kina', 'thanks the helpers for the pumpkin field'),
    ('118-', r'MORIE', 'Machi', 'the Kikwi call "keee-paleep"'),
    ('122-', r'TOWN4_(00|29)$', 'Piper', 'cooks and serves at the bazaar (likely)'),
    ('122-', r'TOWN4_16', 'Croo', 'the retired man who likes a chat (likely)'),
    ('122-', r'TOWN4_17', 'Dovos', 'the gourmet of the bazaar restaurant (likely)'),
    ('117-', r'P_A_0[1378]$', 'Keet', 'would do anything for Kina (likely)'),
    ('123-', r'TOWN5_(2[78]|3\d|9[567]|10[3-6])$', 'Goselle', 'the antiques and their price (Fi: Goselle adores antiques)'),
    ('122-', r'TOWN4_06', 'Gondo', 'his long greeting and Scrapper'),
    ('122-', r'TOWN4_(07|08|15_02)', 'Greba', 'complains about her son at the Scrap Shop'),
    ('122-', r'TOWN4_(09|13|15$|12_02|22_02)', 'Wryna', 'looking for her daughter Kukiel'),
    ('122-', r'TOWN4_(10|11)$', 'Kukiel', 'says it is her own house; dreams of Uncle Bats'),
    ('122-', r'TOWN4_(14|12$)', 'Jakamar', "speaks of his wife and his girl"),
    ('123-', r'TOWN5_(19|21|22(_\d+)?|2[345](_\d+)?)$', 'Pipit', 'argues with his mother, night patrol'),
    ('123-', r'TOWN5_(5\d|[6-8]\d|9[0-4]|10[012])$', 'Peatrice', 'the Item Check, at the counter and at home'),
    ('123-', r'TOWN5_(0\d|1[01345678]|14a|15(_\d+)?|20|26|29|57|84|98|99|105)$', 'Mallara', 'asks after her Pipit, wants the house cleaned'),
    ('199-', r'Demo03_03', 'Zelda', 'wakes the sleepyhead'),
    ('202-', r'FR_D2_30', 'Ghirahim', 'trying to revive the demon king'),
    ('299-', r'Demo21_01', 'Ghirahim', 'the rest of his own speech'),
    ('300-', r'MT_F1_IN', 'Impa', 'the guide ahead of Zelda (likely, not certain)'),
    ('351-', r'SAL351_10', 'Mogma*', 'asks for work, talks like a Mogma (likely)'),
    ('399-', r'Demo29_01', 'Impa', 'speaks to Zelda as her guardian'),
    ('404-', r'DF3_', 'Lanayru', 'the sick dragon healed by the fruit of the Life Tree'),
    ('500-', r'CF_(0[123]|22|24|37)', 'Groose', 'loads the Groosenator, plans to take Zelda home'),
    ('500-', r'CF_(13|25)', 'The Old One', 'calls the young one, tells how to seal the beast'),
    ('501-', r'Chair_1', 'Groose', 'calls the Sealed Temple\'s keeper "the old girl"'),
    ('501-', r'Chair_2', 'The Old One', 'speaks of the temple and the red-haired fellow'),
]

# Nobody to name: which stand-in voice (characters.py), one per conversation, by what the lines suggest
ANON = [
    ('100-', r'TW_12_0[147]$', 'woman_young2', 'the same girl student'), ('122-', r'TOWN4_02', 'man_young', 'calls himself a big guy'),
    ('100-', r'TW_(01|57_02)', 'man_young', 'a classmate cheering'), ('100-', r'TW_(04)', 'man', 'the man repairing the gate'),
    ('100-', r'TW_05', 'boy', 'after a stag beetle without a net'), ('100-', r'TW_(09|57_03)', 'woman_young', 'dreams of playing the goddess'),
    ('100-', r'TW_11', 'man_young2', 'upperclassmen at the academy'), ('100-', r'TW_12_0[235]', 'woman_young2', '"don\'t men open doors for a lady"'),
    ('100-', r'TW_12', 'man_young', 'a student wishing luck'), ('100-', r'TW_13', 'woman', 'pities the statue'),
    ('100-', r'TW_16', 'woman_young', 'in the girls\' rooms'), ('100-', r'TW_(23|57)', 'man', 'a knight on patrol'),
    ('115-', r'TOWN2_(49|19[567])$', 'man2', 'snoring'), 
    ('115-', r'TOWN2_160', 'woman_young', '"getting more handsome"'), ('115-', r'TOWN2_161', 'man_young2', '"not the only goddess in my life"'),
    ('117-', r'NPCB', 'man_old', 'the old man who saw a demon'), ('117-', r'NPCA_0[1-3]', 'man2', 'a doubting customer'),
    ('117-', r'NPCA', 'man', 'a customer who likes Kina\'s singing'), ('117-', r'P_A', 'man_young', 'customers keen to help Kina'),
    ('117-', r'MOB_5', 'man2', 'a night customer'), ('117-', r'MOB', 'woman2', 'town gossip'),
    ('118-', r'SEBA', 'man_young', 'trains at night to get strong'), ('118-', r'MALE', 'man2', 'the file calls him MALE'),
    ('118-', r'FEMALE', 'woman2', 'the file calls her FEMALE'), ('118-', r'KID', 'boy', 'the file calls him KID'),
    ('118-', r'DOOR', 'standin', 'a description, not speech'),
    ('122-', r'TOWN4_(01|32|33)', 'man2', 'a neighbour'), ('122-', r'TOWN4_(02|18)', 'woman_young', 'a student hearing rumours'),
    ('122-', r'TOWN4_(03|21|25)', 'man_young', 'a young man'), ('122-', r'TOWN4_(05)', 'boy', '"my mom"'), ('122-', r'TOWN4_27', 'girl', '"hey mister"'),
    ('122-', r'TOWN4_(04|19|28)', 'woman_young2', 'mirror, mirror'), ('122-', r'TOWN4_15', 'woman', 'the neighbour she grumbles with'),
    ('122-', r'TOWN4_16', 'man_old', 'calls himself old, gives advice'), ('122-', r'TOWN4_17', 'man_young2', 'praising the food'),
    ('122-', r'TOWN4_22', 'woman', 'the statue is gone'), ('122-', r'TOWN4_12', 'woman2', 'a neighbour watching Kukiel'),
    ('123-', r'TOWN5_', 'woman', 'a woman of the house'),
    ('124-', r'TOWN6', 'man2', 'the night seller of treasures'),
]

ROBOT_TIC = re.compile(r'\b([bv]?[vz]rr+[a-z]*t|[vz]rr+m+|vwe+p|bz+r?t|bzz+|phoo-we+[pt]|phw+ing)\b', re.I)


def by_rule(mfile, label):
    for prefix, rx, who in RULES:
        if mfile.startswith(prefix) and re.match(rx, label or ''):
            return who
    for prefix, rx, who, _ in READ:
        if mfile.startswith(prefix) and re.match(rx, label or ''):
            return who
    return None


def standin_of(mfile, label):
    """the stand-in voice of a line nobody is named for"""
    for prefix, rx, voice, _ in ANON:
        if mfile.startswith(prefix) and re.match(rx, label or ''):
            return voice
    return 'standin'


def assign(mfile, label, window, attr_speaker, names, text):
    """-> (speaker or None, source). `names` = SNAME index -> name."""
    if attr_speaker >= 2 and attr_speaker - 2 in names:
        return names[attr_speaker - 2], 'game'
    if window in FI_WINDOWS:
        return FI_WINDOWS[window], 'window'
    who = by_rule(mfile, label)
    if who == '':
        return None, 'anon'
    if who:
        return who, 'rule'
    if ROBOT_TIC.search(text):
        return 'Ancient robot*', 'tic'
    return None, '-'
