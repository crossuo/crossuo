// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2016 Hotride
// SPDX-License-Identifier: AGPL-3.0-or-later
// SPDX-FileCopyrightText: 2020 Danny Angelo Carminati Grein

#include "PacketManager.h"
#include "../Renderer/RenderShader.h" // g_ColorizerShader and friends
#include "Globals.h"
#include "GumpManager.h"
#include "../Gumps/GumpOpenUrlConfirm.h"
#include "ConfigManager.h"
#include "CustomHousesManager.h"
#include "ClilocManager.h"
#include "Network/PacketMessage.h"
#include "ObjectPropertiesManager.h"
#include "ColorManager.h"
#include "FontsManager.h"
#include "AnimationManager.h"
#include "EffectManager.h"
#include "Platform.h"
#include "ScreenEffectManager.h"
#include "CorpseManager.h"
#include "SkillsManager.h"
#include "MapManager.h"
#include "Walker/WalkData.h"
#include "Waypoints.h"
#include "ConnectionManager.h"
#include "ChatManager.h"
#include "SoundManager.h" // g_SoundManager (stop-music command)
#include <cstddef>
#include <cstdint>
#include <algorithm>
#include <cstring>
#include <vector>
#include <xuocore/uodata_color.h>
#if defined(XUO_ASSISTANT)
#include <config/assistantconfig.h> // xuoassist::g_AssistantConfig (speech filters, font color)
#include <core/assistantevents.h>   // xuoassist::g_AssistantEvents (journal, JMT_* flags)
#include <core/global.h>    // xuoassist mirrored state (light, weather, season, status requests)
#include "../Misc.h"        // pack16 (the morph/corpse-graphic in-place 0x78 patches)
#include <core/assist.h>    // xuoassist::g_Assistant (status requests)
#include <core/shopagent.h> // xuoassist::g_ShopAgent (buy-list agent)
#include <managers/menumanager.h>        // xuoassist::g_MenuManager
#include <managers/trademanager.h>       // xuoassist::g_TradeManager
#include <managers/guildmanager.h>       // xuoassist::g_GuildManager (guild chat speaker names)
#include <managers/promptmanager.h>      // xuoassist::g_PromptManager (macro wait)
#include <managers/gumpmanager.h>        // xuoassist::g_GumpManager
#include <managers/contextmenumanager.h> // xuoassist::g_ContextMenuManager
#endif
#include <external/zlib_amalg.h>
#include <common/str.h>
#include <xuocore/uodata.h>
#include <xuocore/text_parser.h>
#include "revision.h"
#include "../MultiMap.h"
#include "../Point.h"
#include "../Config.h"
#include "../CrossUO.h"
#include "../CityList.h"
#include "../ToolTip.h"
#include "../Target.h"
#include "../Weather.h"
#include "../TargetGump.h"
#include "../Party.h"
#include "../ServerList.h"
#include "../QuestArrow.h"
#include "../GameWindow.h"
#include "../Multi.h"
#include "../ContainerStack.h"
#include "../Container.h"
#include "../CharacterList.h"
#include "../TextEngine/GameConsole.h"
#include "../GameObjects/GameItem.h"
#include "../GameObjects/GameWorld.h"
#include "../GameObjects/ObjectOnCursor.h"
#include "../GameObjects/GamePlayer.h"
#include "../GameObjects/GameEffectMoving.h"
#include "../Gumps/Gump.h"
#include "../Gumps/GumpSecureTrading.h"
#include "../Gumps/GumpShop.h"
#include "../Gumps/GumpBook.h"
#include "../Gumps/GumpMap.h"
#include "../Gumps/GumpTip.h"
#include "../Gumps/GumpProfile.h"
#include "../Gumps/GumpDye.h"
#include "../Gumps/GumpRaceChange.h"
#include "../Gumps/GumpGeneric.h"
#include "../Gumps/GumpMenu.h"
#include "../Gumps/GumpBuff.h"
#include "../Gumps/GumpGrayMenu.h"
#include "../Gumps/GumpPopupMenu.h"
#include "../Gumps/GumpSpellbook.h"
#include "../Gumps/GumpSpell.h"
#include "../Gumps/GumpPaperdoll.h"
#include "../Gumps/GumpTextEntryDialog.h"
#include "../Gumps/GumpBulletinBoard.h"
#include "../Gumps/GumpBulletinBoardItem.h"
#include "../Gumps/GumpCustomHouse.h"
#include "../Gumps/GumpContainer.h"
#include "../Gumps/GumpSkills.h"
#include "../GUI/GUIShopItem.h"
#include "../GUI/GUIHTMLGump.h"
#include "../ScreenStages/MainScreen.h"
#include "../ScreenStages/GameScreen.h"
#include "../ScreenStages/ConnectionScreen.h"
#include "../ScreenStages/CharacterListScreen.h"
#include "../Network/Packets.h"
#include "../Walker/Walker.h"
#include "../Walker/PathFinder.h"
#include "../TextEngine/TextData.h"

CPacketManager g_PacketManager;

#define UMSG(save, size) { save, "?", size, DIR_BOTH, 0 }
// A message type sent to the server
#define SMSG(save, name, size) { save, name, size, DIR_SEND, 0 }
// A message type received from the server
#define RMSG(save, name, size) { save, name, size, DIR_RECV, 0 }
// A message type transmitted in both directions
#define BMSG(save, name, size) { save, name, size, DIR_BOTH, 0 }
// Message types that have handler methods
#define RMSGH(save, name, size, rmethod)                                                           \
    { save, name, size, DIR_RECV, &CPacketManager::Handle##rmethod }
#define BMSGH(save, name, size, rmethod)                                                           \
    { save, name, size, DIR_BOTH, &CPacketManager::Handle##rmethod }

CPacketInfo CPacketManager::m_Packets[0x100] = {
    /*0x00*/ SMSG(XUO_SAVE_PACKET, "Create Character", 0x68),
    /*0x01*/ SMSG(XUO_SAVE_PACKET, "Disconnect", 0x05),
    /*0x02*/ SMSG(XUO_IGNORE_PACKET, "Walk Request", 0x07),
    /*0x03*/ BMSGH(XUO_SAVE_PACKET, "Client Talk", PACKET_VARIABLE_SIZE, ClientTalk),
    /*0x04*/ BMSG(XUO_SAVE_PACKET, "Request God mode (God client)", 0x02),
    /*0x05*/ SMSG(XUO_IGNORE_PACKET, "Attack", 0x05),
    /*0x06*/ SMSG(XUO_IGNORE_PACKET, "Double Click", 0x05),
    /*0x07*/ SMSG(XUO_SAVE_PACKET, "Pick Up Item", 0x07),
    /*0x08*/ SMSG(XUO_SAVE_PACKET, "Drop Item", 0x0e),
    /*0x09*/ SMSG(XUO_IGNORE_PACKET, "Single Click", 0x05),
    /*0x0A*/ BMSG(XUO_SAVE_PACKET, "Edit (God client)", 0x0b),
    /*0x0B*/ RMSGH(XUO_IGNORE_PACKET, "Damage Visualization", 0x07, Damage),
    /*0x0C*/ BMSG(XUO_SAVE_PACKET, "Edit tiledata (God client)", PACKET_VARIABLE_SIZE),
    /*0x0D*/ BMSG(XUO_SAVE_PACKET, "Edit NPC data (God client)", 0x03),
    /*0x0E*/ BMSG(XUO_SAVE_PACKET, "Edit template data (God client)", 0x01),
    /*0x0F*/ UMSG(XUO_SAVE_PACKET, 0x3d),
    /*0x10*/ BMSG(XUO_SAVE_PACKET, "Edit hue data (God client)", 0xd7),
    /*0x11*/ RMSGH(XUO_IGNORE_PACKET, "Character Status", PACKET_VARIABLE_SIZE, CharacterStatus),
    /*0x12*/ SMSG(XUO_IGNORE_PACKET, "Perform Action", PACKET_VARIABLE_SIZE),
    /*0x13*/ SMSG(XUO_IGNORE_PACKET, "Client Equip Item", 0x0a),
    /*0x14*/ BMSG(XUO_SAVE_PACKET, "Change tile Z (God client)", 0x06),
    /*0x15*/ BMSGH(XUO_SAVE_PACKET, "Follow", 0x09, Follow),
    /*0x16*/ RMSGH(XUO_SAVE_PACKET, "Health status bar update (0x16)", 0x01, NewHealthbarUpdate),
    /*0x17*/
    RMSGH(
        XUO_IGNORE_PACKET,
        "Health status bar update (KR)",
        PACKET_VARIABLE_SIZE,
        NewHealthbarUpdate),
    /*0x18*/ BMSG(XUO_SAVE_PACKET, "Add script (God client)", PACKET_VARIABLE_SIZE),
    /*0x19*/ BMSG(XUO_SAVE_PACKET, "Edit NPC speech (God client)", PACKET_VARIABLE_SIZE),
    /*0x1A*/ RMSGH(XUO_SAVE_PACKET, "Update Item", PACKET_VARIABLE_SIZE, UpdateItem),
    /*0x1B*/ RMSGH(XUO_SAVE_PACKET, "Enter World", 0x25, EnterWorld),
    /*0x1C*/ RMSGH(XUO_IGNORE_PACKET, "Server Talk", PACKET_VARIABLE_SIZE, Talk),
    /*0x1D*/ RMSGH(XUO_SAVE_PACKET, "Delete Object", 0x05, DeleteObject),
    /*0x1E*/ BMSG(XUO_SAVE_PACKET, "Animate?", 0x04),
    /*0x1F*/ BMSG(XUO_SAVE_PACKET, "Explode?", 0x08),
    /*0x20*/ RMSGH(XUO_SAVE_PACKET, "Update Player", 0x13, UpdatePlayer),
    /*0x21*/ RMSGH(XUO_IGNORE_PACKET, "Deny Walk", 0x08, DenyWalk),
    /*0x22*/ BMSGH(XUO_IGNORE_PACKET, "Confirm Walk", 0x03, ConfirmWalk),
    /*0x23*/ RMSGH(XUO_SAVE_PACKET, "Drag Animation", 0x1a, DragAnimation),
    /*0x24*/ RMSGH(XUO_SAVE_PACKET, "Open Container", 0x07, OpenContainer),
    /*0x25*/ RMSGH(XUO_SAVE_PACKET, "Update Contained Item", 0x14, UpdateContainedItem),
    /*0x26*/ BMSG(XUO_SAVE_PACKET, "Kick client (God client)", 0x05),
    /*0x27*/ RMSGH(XUO_SAVE_PACKET, "Deny Move Item", 0x02, DenyMoveItem),
    /*0x28*/ RMSGH(XUO_SAVE_PACKET, "End dragging item", 0x05, EndDraggingItem),
    /*0x29*/ RMSGH(XUO_SAVE_PACKET, "Drop Item Accepted", 0x01, DropItemAccepted),
    /*0x2A*/ RMSG(XUO_SAVE_PACKET, "Blood mode", 0x05),
    /*0x2B*/ BMSG(XUO_SAVE_PACKET, "Toggle God mode (God client)", 0x02),
    /*0x2C*/ BMSGH(XUO_IGNORE_PACKET, "Death Screen", 0x02, DeathScreen),
    /*0x2D*/ RMSGH(XUO_SAVE_PACKET, "Mobile Attributes", 0x11, MobileAttributes),
    /*0x2E*/ RMSGH(XUO_SAVE_PACKET, "Server Equip Item", 0x0f, EquipItem),
    /*0x2F*/ RMSG(XUO_SAVE_PACKET, "Combat Notification", 0x0a),
    /*0x30*/ RMSG(XUO_SAVE_PACKET, "Attack ok", 0x05),
    /*0x31*/ RMSG(XUO_SAVE_PACKET, "Attack end", 0x01),
    /*0x32*/ BMSGH(XUO_SAVE_PACKET, "Toggle hack mover (God client)", 0x02, ToggleHackMover),
    /*0x33*/ RMSGH(XUO_IGNORE_PACKET, "Pause Control", 0x02, PauseControl),
    /*0x34*/ SMSG(XUO_IGNORE_PACKET, "Status Request", 0x0a),
    /*0x35*/ BMSG(XUO_SAVE_PACKET, "Resource type (God client)", 0x28d),
    /*0x36*/ BMSG(XUO_SAVE_PACKET, "Resource tile data (God client)", PACKET_VARIABLE_SIZE),
    /*0x37*/ BMSG(XUO_SAVE_PACKET, "Move object (God client)", 0x08),
    /*0x38*/ RMSGH(XUO_SAVE_PACKET, "Pathfinding", 0x07, Pathfinding),
    /*0x39*/ BMSG(XUO_SAVE_PACKET, "Remove group (God client)", 0x09),
    /*0x3A*/ BMSGH(XUO_IGNORE_PACKET, "Update Skills", PACKET_VARIABLE_SIZE, UpdateSkills),
    /*0x3B*/ BMSGH(XUO_IGNORE_PACKET, "Vendor Buy Reply", PACKET_VARIABLE_SIZE, BuyReply),
    /*0x3C*/
    RMSGH(XUO_SAVE_PACKET, "Update Contained Items", PACKET_VARIABLE_SIZE, UpdateContainedItems),
    /*0x3D*/ BMSG(XUO_SAVE_PACKET, "Ship (God client)", 0x02),
    /*0x3E*/ BMSG(XUO_SAVE_PACKET, "Versions (God client)", 0x25),
    /*0x3F*/ BMSG(XUO_SAVE_PACKET, "Update Statics (God Client)", PACKET_VARIABLE_SIZE),
    /*0x40*/ BMSG(XUO_SAVE_PACKET, "Update terrains (God client)", 0xc9),
    /*0x41*/ BMSG(XUO_SAVE_PACKET, "Update terrains (God client)", PACKET_VARIABLE_SIZE),
    /*0x42*/ BMSG(XUO_SAVE_PACKET, "Update art (God client)", PACKET_VARIABLE_SIZE),
    /*0x43*/ BMSG(XUO_SAVE_PACKET, "Update animation (God client)", 0x229),
    /*0x44*/ BMSG(XUO_SAVE_PACKET, "Update hues (God client)", 0x2c9),
    /*0x45*/ BMSG(XUO_SAVE_PACKET, "Version OK (God client)", 0x05),
    /*0x46*/ BMSG(XUO_SAVE_PACKET, "New art (God client)", PACKET_VARIABLE_SIZE),
    /*0x47*/ BMSG(XUO_SAVE_PACKET, "New terrain (God client)", 0x0b),
    /*0x48*/ BMSG(XUO_SAVE_PACKET, "New animation (God client)", 0x49),
    /*0x49*/ BMSG(XUO_SAVE_PACKET, "New hues (God client)", 0x5d),
    /*0x4A*/ BMSG(XUO_SAVE_PACKET, "Destroy art (God client)", 0x05),
    /*0x4B*/ BMSG(XUO_SAVE_PACKET, "Check version (God client)", 0x09),
    /*0x4C*/ BMSG(XUO_SAVE_PACKET, "Script names (God client)", PACKET_VARIABLE_SIZE),
    /*0x4D*/ BMSG(XUO_SAVE_PACKET, "Edit script (God client)", PACKET_VARIABLE_SIZE),
    /*0x4E*/ RMSGH(XUO_IGNORE_PACKET, "Personal Light Level", 0x06, PersonalLightLevel),
    /*0x4F*/ RMSGH(XUO_IGNORE_PACKET, "Global Light Level", 0x02, LightLevel),
    /*0x50*/ BMSG(XUO_IGNORE_PACKET, "Board header", PACKET_VARIABLE_SIZE),
    /*0x51*/ BMSG(XUO_IGNORE_PACKET, "Board message", PACKET_VARIABLE_SIZE),
    /*0x52*/ BMSG(XUO_IGNORE_PACKET, "Post board message", PACKET_VARIABLE_SIZE),
    /*0x53*/ RMSGH(XUO_SAVE_PACKET, "Error Code", 0x02, ErrorCode),
    /*0x54*/ RMSGH(XUO_SAVE_PACKET, "Sound Effect", 0x0c, PlaySoundEffect),
    /*0x55*/ RMSGH(XUO_IGNORE_PACKET, "Login Complete", 0x01, LoginComplete),
    /*0x56*/ BMSGH(XUO_IGNORE_PACKET, "Map Data", 0x0b, MapData),
    /*0x57*/ BMSG(XUO_SAVE_PACKET, "Update regions (God client)", 0x6e),
    /*0x58*/ BMSG(XUO_SAVE_PACKET, "New region (God client)", 0x6a),
    /*0x59*/ BMSG(XUO_SAVE_PACKET, "New content FX (God client)", PACKET_VARIABLE_SIZE),
    /*0x5A*/ BMSG(XUO_SAVE_PACKET, "Update content FX (God client)", PACKET_VARIABLE_SIZE),
    /*0x5B*/ RMSGH(XUO_IGNORE_PACKET, "Set Time", 0x04, SetTime),
    /*0x5C*/ BMSG(XUO_SAVE_PACKET, "Restart Version", 0x02),
    /*0x5D*/ SMSG(XUO_IGNORE_PACKET, "Select Character", 0x49),
    /*0x5E*/ BMSG(XUO_SAVE_PACKET, "Server list (God client)", PACKET_VARIABLE_SIZE),
    /*0x5F*/ BMSG(XUO_SAVE_PACKET, "Add server (God client)", 0x31),
    /*0x60*/ BMSG(XUO_SAVE_PACKET, "Remove server (God client)", 0x05),
    /*0x61*/ BMSG(XUO_SAVE_PACKET, "Destroy static (God client)", 0x09),
    /*0x62*/ BMSG(XUO_SAVE_PACKET, "Move static (God client)", 0x0f),
    /*0x63*/ BMSG(XUO_SAVE_PACKET, "Area load (God client)", 0x0d),
    /*0x64*/ BMSG(XUO_SAVE_PACKET, "Area load request (God client)", 0x01),
    /*0x65*/ RMSGH(XUO_IGNORE_PACKET, "Set Weather", 0x04, SetWeather),
    /*0x66*/ BMSGH(XUO_IGNORE_PACKET, "Book Page Data", PACKET_VARIABLE_SIZE, BookData),
    /*0x67*/ BMSG(XUO_SAVE_PACKET, "Simped? (God client)", 0x15),
    /*0x68*/ BMSG(XUO_SAVE_PACKET, "Script attach (God client)", PACKET_VARIABLE_SIZE),
    /*0x69*/ BMSG(XUO_SAVE_PACKET, "Friends (God client)", PACKET_VARIABLE_SIZE),
    /*0x6A*/ BMSG(XUO_SAVE_PACKET, "Notify friend (God client)", 0x03),
    /*0x6B*/ BMSG(XUO_SAVE_PACKET, "Key use (God client)", 0x09),
    /*0x6C*/ BMSGH(XUO_IGNORE_PACKET, "Target Data", 0x13, Target),
    /*0x6D*/ RMSGH(XUO_SAVE_PACKET, "Play Music", 0x03, PlayMusic),
    /*0x6E*/ RMSGH(XUO_IGNORE_PACKET, "Character Animation", 0x0e, CharacterAnimation),
    /*0x6F*/ BMSGH(XUO_IGNORE_PACKET, "Secure Trading", PACKET_VARIABLE_SIZE, SecureTrading),
    /*0x70*/ RMSGH(XUO_IGNORE_PACKET, "Graphic Effect", 0x1c, GraphicEffect),
    /*0x71*/
    BMSGH(XUO_IGNORE_PACKET, "Bulletin Board Data", PACKET_VARIABLE_SIZE, BulletinBoardData),
    /*0x72*/ BMSGH(XUO_IGNORE_PACKET, "War Mode", 0x05, Warmode),
    /*0x73*/ BMSGH(XUO_IGNORE_PACKET, "Ping", 0x02, Ping),
    /*0x74*/ RMSGH(XUO_IGNORE_PACKET, "Vendor Buy List", PACKET_VARIABLE_SIZE, BuyList),
    /*0x75*/ SMSG(XUO_SAVE_PACKET, "Rename Character", 0x23),
    /*0x76*/ RMSG(XUO_SAVE_PACKET, "New Subserver", 0x10),
    /*0x77*/ RMSGH(XUO_SAVE_PACKET, "Update Character", 0x11, UpdateCharacter),
    /*0x78*/ RMSGH(XUO_SAVE_PACKET, "Update Object", PACKET_VARIABLE_SIZE, UpdateObject),
    /*0x79*/ BMSG(XUO_SAVE_PACKET, "Resource query (God client)", 0x09),
    /*0x7A*/ BMSG(XUO_SAVE_PACKET, "Resource data (God client)", PACKET_VARIABLE_SIZE),
    /*0x7B*/ RMSG(XUO_SAVE_PACKET, "Sequence?", 0x02),
    /*0x7C*/ RMSGH(XUO_IGNORE_PACKET, "Open Menu Gump", PACKET_VARIABLE_SIZE, OpenMenu),
    /*0x7D*/ SMSG(XUO_IGNORE_PACKET, "Menu Choice", 0x0d),
    /*0x7E*/ BMSG(XUO_SAVE_PACKET, "God view query (God client)", 0x02),
    /*0x7F*/ BMSG(XUO_SAVE_PACKET, "God view data (God client)", PACKET_VARIABLE_SIZE),
    /*0x80*/ SMSG(XUO_IGNORE_PACKET, "First Login", 0x3e),
    /*0x81*/ RMSGH(XUO_SAVE_PACKET, "Change character", PACKET_VARIABLE_SIZE, LegacyServerList),
    /*0x82*/ RMSGH(XUO_IGNORE_PACKET, "Login Error", 0x02, LoginError),
    /*0x83*/ SMSG(XUO_IGNORE_PACKET, "Delete Character", 0x27),
    /*0x84*/ BMSG(XUO_SAVE_PACKET, "Change password", 0x45),
    /*0x85*/
    RMSGH(XUO_IGNORE_PACKET, "Character List Notification", 0x02, CharacterListNotification),
    /*0x86*/
    RMSGH(XUO_IGNORE_PACKET, "Resend Character List", PACKET_VARIABLE_SIZE, ResendCharacterList),
    /*0x87*/ BMSG(XUO_SAVE_PACKET, "Send resources (God client)", PACKET_VARIABLE_SIZE),
    /*0x88*/ RMSGH(XUO_IGNORE_PACKET, "Open Paperdoll", 0x42, OpenPaperdoll),
    /*0x89*/ RMSGH(XUO_SAVE_PACKET, "Corpse Equipment", PACKET_VARIABLE_SIZE, CorpseEquipment),
    /*0x8A*/ BMSG(XUO_SAVE_PACKET, "Trigger edit (God client)", PACKET_VARIABLE_SIZE),
    /*0x8B*/ RMSG(XUO_SAVE_PACKET, "Display sign gump", PACKET_VARIABLE_SIZE),
    /*0x8C*/ RMSGH(XUO_IGNORE_PACKET, "Relay Server", 0x0b, RelayServer),
    /*0x8D*/ SMSG(XUO_SAVE_PACKET, "UO3D create character", PACKET_VARIABLE_SIZE),
    /*0x8E*/ BMSG(XUO_SAVE_PACKET, "Move character (God client)", PACKET_VARIABLE_SIZE),
    /*0x8F*/ UMSG(XUO_SAVE_PACKET, PACKET_VARIABLE_SIZE),
    /*0x90*/ RMSGH(XUO_IGNORE_PACKET, "Display Map", 0x13, DisplayMap),
    /*0x91*/ SMSG(XUO_IGNORE_PACKET, "Second Login", 0x41),
    /*0x92*/ BMSG(XUO_SAVE_PACKET, "Update multi data (God client)", PACKET_VARIABLE_SIZE),
    /*0x93*/ RMSGH(XUO_IGNORE_PACKET, "Open Book", 0x63, OpenBook),
    /*0x94*/ BMSG(XUO_SAVE_PACKET, "Update skills data (God client)", PACKET_VARIABLE_SIZE),
    /*0x95*/ BMSGH(XUO_IGNORE_PACKET, "Dye Data", 0x09, DyeData),
    /*0x96*/ BMSG(XUO_SAVE_PACKET, "Game central monitor (God client)", PACKET_VARIABLE_SIZE),
    /*0x97*/ RMSGH(XUO_SAVE_PACKET, "Move Player", 0x02, MovePlayer),
    /*0x98*/ RMSGH(XUO_SAVE_PACKET, "Update mobile name", PACKET_VARIABLE_SIZE, UpdateName),
    /*0x99*/ BMSGH(XUO_SAVE_PACKET, "Multi Placement", 0x1a, MultiPlacement),
    /*0x9A*/ BMSGH(XUO_SAVE_PACKET, "ASCII Prompt", PACKET_VARIABLE_SIZE, ASCIIPrompt),
    /*0x9B*/ SMSG(XUO_IGNORE_PACKET, "Help Request", 0x102),
    /*0x9C*/ BMSG(XUO_SAVE_PACKET, "Assistant request (God client)", 0x135),
    /*0x9D*/ BMSG(XUO_SAVE_PACKET, "GM single (God client)", 0x33),
    /*0x9E*/ RMSGH(XUO_IGNORE_PACKET, "Vendor Sell List", PACKET_VARIABLE_SIZE, SellList),
    /*0x9F*/ SMSG(XUO_IGNORE_PACKET, "Vendor Sell Reply", PACKET_VARIABLE_SIZE),
    /*0xA0*/ SMSG(XUO_IGNORE_PACKET, "Select Server", 0x03),
    /*0xA1*/ RMSGH(XUO_IGNORE_PACKET, "Update Hitpoints", 0x09, UpdateHitpoints),
    /*0xA2*/ RMSGH(XUO_IGNORE_PACKET, "Update Mana", 0x09, UpdateMana),
    /*0xA3*/ RMSGH(XUO_IGNORE_PACKET, "Update Stamina", 0x09, UpdateStamina),
    /*0xA4*/ SMSG(XUO_SAVE_PACKET, "System Information", 0x95),
    /*0xA5*/ RMSGH(XUO_SAVE_PACKET, "Open URL", PACKET_VARIABLE_SIZE, OpenUrl),
    /*0xA6*/ RMSGH(XUO_IGNORE_PACKET, "Tip Window", PACKET_VARIABLE_SIZE, TipWindow),
    /*0xA7*/ SMSG(XUO_SAVE_PACKET, "Request Tip", 0x04),
    /*0xA8*/ RMSGH(XUO_IGNORE_PACKET, "Server List", PACKET_VARIABLE_SIZE, ServerList),
    /*0xA9*/ RMSGH(XUO_IGNORE_PACKET, "Character List", PACKET_VARIABLE_SIZE, CharacterList),
    /*0xAA*/ RMSGH(XUO_IGNORE_PACKET, "Attack Reply", 0x05, AttackCharacter),
    /*0xAB*/ RMSGH(XUO_SAVE_PACKET, "Text Entry Dialog", PACKET_VARIABLE_SIZE, TextEntryDialog),
    /*0xAC*/ SMSG(XUO_SAVE_PACKET, "Text Entry Dialog Reply", PACKET_VARIABLE_SIZE),
    /*0xAD*/ SMSG(XUO_IGNORE_PACKET, "Unicode Client Talk", PACKET_VARIABLE_SIZE),
    /*0xAE*/ RMSGH(XUO_IGNORE_PACKET, "Unicode Server Talk", PACKET_VARIABLE_SIZE, UnicodeTalk),
    /*0xAF*/ RMSGH(XUO_SAVE_PACKET, "Display Death", 0x0d, DisplayDeath),
    /*0xB0*/ RMSGH(XUO_IGNORE_PACKET, "Open Gump", PACKET_VARIABLE_SIZE, OpenGump),
    /*0xB1*/ SMSG(XUO_IGNORE_PACKET, "Gump Choice", PACKET_VARIABLE_SIZE),
    /*0xB2*/ RMSGH(XUO_SAVE_PACKET, "Chat Data", PACKET_VARIABLE_SIZE, ChatMessage),
    /*0xB3*/ BMSG(XUO_SAVE_PACKET, "Chat Command", PACKET_VARIABLE_SIZE),
    /*0xB4*/ BMSG(XUO_SAVE_PACKET, "Target object list (God client)", PACKET_VARIABLE_SIZE),
    /*0xB5*/ BMSGH(XUO_SAVE_PACKET, "Open Chat Window", 0x40, OpenChat),
    /*0xB6*/ SMSG(XUO_SAVE_PACKET, "Popup Help Request", 0x09),
    /*0xB7*/ RMSGH(XUO_SAVE_PACKET, "Popup Help Data", PACKET_VARIABLE_SIZE, PopupHelpData),
    /*0xB8*/
    BMSGH(XUO_IGNORE_PACKET, "Character Profile", PACKET_VARIABLE_SIZE, CharacterProfile),
    /*0xB9*/ RMSGH(XUO_SAVE_PACKET, "Enable locked client features", 0x03, EnableLockedFeatures),
    /*0xBA*/ RMSGH(XUO_IGNORE_PACKET, "Display Quest Arrow", 0x06, DisplayQuestArrow),
    /*0xBB*/ BMSGH(XUO_SAVE_PACKET, "Account ID ?", 0x09, UltimaMessenger),
    /*0xBC*/ RMSGH(XUO_IGNORE_PACKET, "Season", 0x03, Season),
    /*0xBD*/ BMSGH(XUO_SAVE_PACKET, "Client Version", PACKET_VARIABLE_SIZE, ClientVersion),
    /*0xBE*/ BMSGH(XUO_SAVE_PACKET, "Assist Version", PACKET_VARIABLE_SIZE, AssistVersion),
    /*0xBF*/ BMSGH(XUO_SAVE_PACKET, "Extended Command", PACKET_VARIABLE_SIZE, ExtendedCommand),
    /*0xC0*/ RMSGH(XUO_IGNORE_PACKET, "Graphical Effect", 0x24, GraphicEffect),
    /*0xC1*/
    RMSGH(XUO_IGNORE_PACKET, "Display cliloc String", PACKET_VARIABLE_SIZE, DisplayClilocString),
    /*0xC2*/ BMSGH(XUO_SAVE_PACKET, "Unicode prompt", PACKET_VARIABLE_SIZE, UnicodePrompt),
    /*0xC3*/ UMSG(XUO_SAVE_PACKET, PACKET_VARIABLE_SIZE),
    /*0xC4*/ RMSGH(XUO_SAVE_PACKET, "Semivisible", 0x06, Semivisible),
    /*0xC5*/ BMSG(XUO_SAVE_PACKET, "Invalid map (God client)", 0xcb),
    /*0xC6*/ RMSGH(XUO_SAVE_PACKET, "Invalid map enable", 0x01, InvalidMapEnable),
    /*0xC7*/ RMSGH(XUO_IGNORE_PACKET, "Graphical Effect", 0x31, GraphicEffect),
    /*0xC8*/ BMSGH(XUO_SAVE_PACKET, "Client View Range", 0x02, ClientViewRange),
    /*0xC9*/ BMSG(XUO_SAVE_PACKET, "Trip time", 0x06),
    /*0xCA*/ BMSGH(XUO_SAVE_PACKET, "UTrip time", 0x06, UserServerPing),
    /*0xCB*/ RMSGH(XUO_SAVE_PACKET, "Global queue count", 0x07, GlobalQueCount),
    /*0xCC*/
    RMSGH(
        XUO_IGNORE_PACKET, "Localized Text Plus String", PACKET_VARIABLE_SIZE, DisplayClilocString),
    /*0xCD*/ UMSG(XUO_SAVE_PACKET, 0x01),
    /*0xCE*/ UMSG(XUO_SAVE_PACKET, PACKET_VARIABLE_SIZE),
    /*0xCF*/ UMSG(XUO_SAVE_PACKET, 0x4e),
    /*0xD0*/ RMSGH(XUO_SAVE_PACKET, "Configuration file", PACKET_VARIABLE_SIZE, ConfigurationFile),
    /*0xD1*/ RMSGH(XUO_IGNORE_PACKET, "Logout", 0x02, Logout),
    /*0xD2*/ RMSGH(XUO_SAVE_PACKET, "Update Character (New)", 0x19, UpdateCharacter),
    /*0xD3*/ RMSGH(XUO_SAVE_PACKET, "Update Object (New)", PACKET_VARIABLE_SIZE, UpdateObject),
    /*0xD4*/ BMSGH(XUO_IGNORE_PACKET, "Open Book (New)", PACKET_VARIABLE_SIZE, OpenBookNew),
    /*0xD5*/ UMSG(XUO_SAVE_PACKET, PACKET_VARIABLE_SIZE),
    /*0xD6*/ BMSGH(XUO_IGNORE_PACKET, "Mega cliloc", PACKET_VARIABLE_SIZE, MegaCliloc),
    /*0xD7*/
    BMSGH(XUO_SAVE_PACKET, "+AoS command", PACKET_VARIABLE_SIZE, GenericAOSCommands),
    /*0xD8*/ RMSGH(XUO_IGNORE_PACKET, "Custom house", PACKET_VARIABLE_SIZE, CustomHouse),
    /*0xD9*/ SMSG(XUO_SAVE_PACKET, "+Metrics", 0x10c),
    /*0xDA*/ BMSG(XUO_SAVE_PACKET, "Mahjong game command", PACKET_VARIABLE_SIZE),
    /*0xDB*/
    RMSGH(XUO_SAVE_PACKET, "Character transfer log", PACKET_VARIABLE_SIZE, CharacterTransferLog),
    /*0xDC*/ RMSGH(XUO_IGNORE_PACKET, "OPL Info Packet", 9, OPLInfo),
    /*0xDD*/
    RMSGH(XUO_IGNORE_PACKET, "Compressed Gump", PACKET_VARIABLE_SIZE, OpenCompressedGump),
    /*0xDE*/ RMSG(XUO_SAVE_PACKET, "Update characters combatants", PACKET_VARIABLE_SIZE),
    /*0xDF*/ RMSGH(XUO_SAVE_PACKET, "Buff/Debuff", PACKET_VARIABLE_SIZE, BuffDebuff),
    /*0xE0*/ SMSG(XUO_SAVE_PACKET, "Bug Report KR", PACKET_VARIABLE_SIZE),
    /*0xE1*/ SMSG(XUO_SAVE_PACKET, "Client Type KR/SA", 0x09),
    /*0xE2*/ RMSGH(XUO_IGNORE_PACKET, "New Character Animation", 0xa, NewCharacterAnimation),
    /*0xE3*/ RMSGH(XUO_SAVE_PACKET, "KR Encryption Responce", 0x4d, KREncryptionResponse),
    /*0xE4*/ UMSG(XUO_SAVE_PACKET, PACKET_VARIABLE_SIZE),
    /*0xE5*/ RMSGH(XUO_SAVE_PACKET, "Display Waypoint", PACKET_VARIABLE_SIZE, DisplayWaypoint),
    /*0xE6*/ RMSGH(XUO_SAVE_PACKET, "Remove Waypoint", PACKET_VARIABLE_SIZE, RemoveWaypoint),
    /*0xE7*/ UMSG(XUO_SAVE_PACKET, PACKET_VARIABLE_SIZE),
    /*0xE8*/ UMSG(XUO_SAVE_PACKET, PACKET_VARIABLE_SIZE),
    /*0xE9*/ UMSG(XUO_SAVE_PACKET, PACKET_VARIABLE_SIZE),
    /*0xEA*/ UMSG(XUO_SAVE_PACKET, PACKET_VARIABLE_SIZE),
    /*0xEB*/ UMSG(XUO_SAVE_PACKET, PACKET_VARIABLE_SIZE),
    /*0xEC*/ SMSG(XUO_SAVE_PACKET, "Equip Macro", PACKET_VARIABLE_SIZE),
    /*0xED*/ SMSG(XUO_SAVE_PACKET, "Unequip item macro", PACKET_VARIABLE_SIZE),
    /*0xEE*/ UMSG(XUO_SAVE_PACKET, PACKET_VARIABLE_SIZE),
    /*0xEF*/ SMSG(XUO_SAVE_PACKET, "KR/2D Client Login/Seed", 0x15),
    /*0xF0*/
    BMSGH(XUO_SAVE_PACKET, "Krrios client special", PACKET_VARIABLE_SIZE, KrriosClientSpecial),
    /*0xF1*/
    BMSGH(
        XUO_SAVE_PACKET,
        "Client-Server Time Synchronization Request",
        PACKET_VARIABLE_SIZE,
        FreeshardList),
    /*0xF2*/
    RMSG(XUO_SAVE_PACKET, "Client-Server Time Synchronization Response", PACKET_VARIABLE_SIZE),
    /*0xF3*/ RMSGH(XUO_SAVE_PACKET, "Update Item (SA)", 0x18, UpdateItemSA),
    /*0xF4*/ UMSG(XUO_SAVE_PACKET, PACKET_VARIABLE_SIZE),
    /*0xF5*/ RMSGH(XUO_IGNORE_PACKET, "Display New Map", 0x15, DisplayMap),
    /*0xF6*/ RMSGH(XUO_SAVE_PACKET, "Boat moving", PACKET_VARIABLE_SIZE, BoatMoving),
    /*0xF7*/ RMSGH(XUO_SAVE_PACKET, "Packets (0xF3) list", PACKET_VARIABLE_SIZE, PacketsList),
    /*0xF8*/ SMSG(XUO_SAVE_PACKET, "Character Creation (7.0.16.0)", 0x6a),
    /*0xF9*/ UMSG(XUO_SAVE_PACKET, PACKET_VARIABLE_SIZE),
    /*0xFA*/ UMSG(XUO_SAVE_PACKET, PACKET_VARIABLE_SIZE),
    /*0xFB*/ UMSG(XUO_SAVE_PACKET, PACKET_VARIABLE_SIZE),
    /*0xFC*/ BMSGH(XUO_SAVE_PACKET, "CrossUO messages", PACKET_VARIABLE_SIZE, CrossMessages),
    /*0xFD*/ RMSGH(XUO_SAVE_PACKET, "Login Delay", PACKET_VARIABLE_SIZE, LoginDelay),
    /*0xFE*/ RMSGH(XUO_SAVE_PACKET, "Razor Handshake", 0x8, RazorNegotiate),
    /*0xFF*/ UMSG(XUO_SAVE_PACKET, PACKET_VARIABLE_SIZE)
};

// This packet is required as reply for a server message 0x03 of type SYSTEM
// if this blob is not sent back, some servers my detect a custom client and think
// we are PlayUO and disconnect us
static uint8_t s_ackPacket[0x28] = { 0x03, 0x00, 0x28, 0x20, 0x00, 0x34, 0x00, 0x03, 0xdb, 0x13,
                                     0x14, 0x3f, 0x45, 0x2c, 0x58, 0x0f, 0x5d, 0x44, 0x2e, 0x50,
                                     0x11, 0xdf, 0x75, 0x5c, 0xe0, 0x3e, 0x71, 0x4f, 0x31, 0x34,
                                     0x05, 0x4e, 0x18, 0x1e, 0x72, 0x0f, 0x59, 0xad, 0xf5, 0x00 };

static void ServerTalkAcknowledge()
{
    // SystemCheckOverride holds only the payload bytes
    uint8_t payload[0x100];
    const size_t len = ParseByteList(g_Config.SystemCheckOverride, payload, sizeof(payload));
    Info(
        Network,
        "SystemCheckOverride: value=%d chars, parsed=%d bytes",
        (int)g_Config.SystemCheckOverride.length(),
        (int)len);
    if (len > 0)
    {
        uint8_t buf[3 + sizeof(payload)];
        buf[0] = 0x03;
        buf[1] = uint8_t((len + 2) >> 8);
        buf[2] = uint8_t(len + 2);
        memcpy(&buf[3], payload, len);
        g_Game.Send(buf, int(len + 3));
        return;
    }
    g_Game.Send(s_ackPacket, sizeof(s_ackPacket));
}

CPacketManager::CPacketManager()
{
    CREATE_MUTEX(m_Mutex);
}

CPacketManager::~CPacketManager()
{
    RELEASE_MUTEX(m_Mutex);
}

bool CPacketManager::AutoLoginNameExists(const astr_t &name) const
{
    if (AutoLoginNames.length() == 0)
    {
        return false;
    }

    auto search = astr_t("|") + name + "|";
    return (AutoLoginNames.find(search) != astr_t::npos);
}

#define CVPRINT(s) TRACE(Network, s)

void CPacketManager::ConfigureClientVersion(uint32_t newClientVersion)
{
    if (newClientVersion < CV_200)
    {
        CVPRINT("Using old client packet sizes (< 2.0.0)");
    }
    else
    {
        CVPRINT("Using standart packet sizes (>= 2.0.0)");
    }

    if (newClientVersion >= CV_500A)
    {
        CVPRINT("Set new length for packet 0x0B (>= 5.0.0a)");
        m_Packets[0x0B].Size = 0x07;
        CVPRINT("Set new length for packet 0x16 (>= 5.0.0a)");
        m_Packets[0x16].Size = PACKET_VARIABLE_SIZE;
        CVPRINT("Set new length for packet 0x31 (>= 5.0.0a)");
        m_Packets[0x31].Size = PACKET_VARIABLE_SIZE;
    }
    else
    {
        CVPRINT("Set standart length for packet 0x0B (< 5.0.0a)");
        m_Packets[0x0B].Size = 0x10A;
        CVPRINT("Set standart length for packet 0x16 (< 5.0.0a)");
        m_Packets[0x16].Size = 0x01;
        CVPRINT("Set standart length for packet 0x31 (< 5.0.0a)");
        m_Packets[0x31].Size = 0x01;
    }

    if (newClientVersion >= CV_5090)
    {
        CVPRINT("Set new length for packet 0xE1 (>= 5.0.9.0)");
        m_Packets[0xE1].Size = PACKET_VARIABLE_SIZE;
    }
    else
    {
        CVPRINT("Set standart length for packet 0xE1 (<= 5.0.9.0)");
        m_Packets[0xE1].Size = 0x09;
    }

    if (newClientVersion >= CV_6013)
    {
        CVPRINT("Set new length for packet 0xE3 (>= 6.0.1.3)");
        m_Packets[0xE3].Size = PACKET_VARIABLE_SIZE;
        CVPRINT("Set new length for packet 0xE6 (>= 6.0.1.3)");
        m_Packets[0xE6].Size = 0x05;
        CVPRINT("Set new length for packet 0xE7 (>= 6.0.1.3)");
        m_Packets[0xE7].Size = 0x0C;
        CVPRINT("Set new length for packet 0xE8 (>= 6.0.1.3)");
        m_Packets[0xE8].Size = 0x0D;
        CVPRINT("Set new length for packet 0xE9 (>= 6.0.1.3)");
        m_Packets[0xE9].Size = 0x4B;
        CVPRINT("Set new length for packet 0xEA (>= 6.0.1.3)");
        m_Packets[0xEA].Size = 0x03;
    }
    else
    {
        CVPRINT("Set standart length for packet 0xE3 (<= 6.0.1.3)");
        m_Packets[0xE3].Size = 0x4D;
        CVPRINT("Set standart length for packet 0xE6 (<= 6.0.1.3)");
        m_Packets[0xE6].Size = PACKET_VARIABLE_SIZE;
        CVPRINT("Set standart length for packet 0xE7 (<= 6.0.1.3)");
        m_Packets[0xE7].Size = PACKET_VARIABLE_SIZE;
        CVPRINT("Set standart length for packet 0xE8 (<= 6.0.1.3)");
        m_Packets[0xE8].Size = PACKET_VARIABLE_SIZE;
        CVPRINT("Set standart length for packet 0xE9 (<= 6.0.1.3)");
        m_Packets[0xE9].Size = PACKET_VARIABLE_SIZE;
        CVPRINT("Set standart length for packet 0xEA (<= 6.0.1.3)");
        m_Packets[0xEA].Size = PACKET_VARIABLE_SIZE;
    }

    if (newClientVersion >= CV_6017)
    {
        CVPRINT("Set new length for packet 0x08 (>= 6.0.1.7)");
        m_Packets[0x08].Size = 0x0F;
        CVPRINT("Set new length for packet 0x25 (>= 6.0.1.7)");
        m_Packets[0x25].Size = 0x15;
    }
    else
    {
        CVPRINT("Set standart length for packet 0x08 (<= 6.0.1.7)");
        m_Packets[0x08].Size = 0x0E;
        CVPRINT("Set standart length for packet 0x25 (<= 6.0.1.7)");
        m_Packets[0x25].Size = 0x14;
    }

    if (newClientVersion == CV_6060)
    {
        CVPRINT("Set new length for packet 0xEE (>= 6.0.6.0)");
        m_Packets[0xEE].Size = 0x2000;
        CVPRINT("Set new length for packet 0xEF (>= 6.0.6.0)");
        m_Packets[0xEF].Size = 0x2000;
        CVPRINT("Set new length for packet 0xF1 (>= 6.0.6.0)");
        m_Packets[0xF1].Size = 0x09;
    }
    else
    {
        CVPRINT("Set standart length for packet 0xEE (<= 6.0.6.0)");
        m_Packets[0xEE].Size = PACKET_VARIABLE_SIZE;
        CVPRINT("Set standart length for packet 0xEF (<= 6.0.6.0)");
        m_Packets[0xEF].Size = 0x15;
        CVPRINT("Set standart length for packet 0xF1 (<= 6.0.6.0)");
        m_Packets[0xF1].Size = PACKET_VARIABLE_SIZE;
    }

    if (newClientVersion >= CV_60142)
    {
        CVPRINT("Set new length for packet 0xB9 (>= 6.0.14.2)");
        m_Packets[0xB9].Size = 0x05;
    }
    else
    {
        CVPRINT("Set standart length for packet 0xB9 (<= 6.0.14.2)");
        m_Packets[0xB9].Size = 0x03;
    }

    if (newClientVersion >= CV_7000)
    {
        CVPRINT("Set new length for packet 0xEE (>= 7.0.0.0)");
        m_Packets[0xEE].Size = 0x2000;
        CVPRINT("Set new length for packet 0xEF (>= 7.0.0.0)");
        m_Packets[0xEF].Size = 0x2000;
        /*CVPRINT("Set new length for packet 0xF0 (>= 7.0.0.0)");
        m_Packets[0xF0].size = 0x2000;
        CVPRINT("Set new length for packet 0xF1 (>= 7.0.0.0)");
        m_Packets[0xF1].size = 0x2000;
        CVPRINT("Set new length for packet 0xF2 (>= 7.0.0.0)");
        m_Packets[0xF2].size = 0x2000;*/
    }
    else
    {
        CVPRINT("Set standart length for packet 0xEE (<= 7.0.0.0)");
        m_Packets[0xEE].Size = PACKET_VARIABLE_SIZE;
        CVPRINT("Set standart length for packet 0xEF (<= 7.0.0.0)");
        m_Packets[0xEF].Size = 0x15;
        /*CVPRINT("Set standart length for packet 0xF0 (<= 7.0.0.0)");
        m_Packets[0xF0].size = PACKET_VARIABLE_SIZE;
        CVPRINT("Set standart length for packet 0xF1 (<= 7.0.0.0)");
        m_Packets[0xF1].size = PACKET_VARIABLE_SIZE;
        CVPRINT("Set standart length for packet 0xF2 (<= 7.0.0.0)");
        m_Packets[0xF2].size = PACKET_VARIABLE_SIZE;*/
    }

    if (newClientVersion >= CV_7090)
    {
        CVPRINT("Set new length for packet 0x24 (>= 7.0.9.0)");
        m_Packets[0x24].Size = 0x09;
        CVPRINT("Set new length for packet 0x99 (>= 7.0.9.0)");
        m_Packets[0x99].Size = 0x1E;
        CVPRINT("Set new length for packet 0xBA (>= 7.0.9.0)");
        m_Packets[0xBA].Size = 0x0A;
        CVPRINT("Set new length for packet 0xF3 (>= 7.0.9.0)");
        m_Packets[0xF3].Size = 0x1A;

        // Already changed in client 7.0.8.2
        CVPRINT("Set new length for packet 0xF1 (>= 7.0.9.0)");
        m_Packets[0xF1].Size = 0x09;
        CVPRINT("Set new length for packet 0xF2 (>= 7.0.9.0)");
        m_Packets[0xF2].Size = 0x19;
    }
    else
    {
        CVPRINT("Set standart length for packet 0x24 (<= 7.0.9.0)");
        m_Packets[0x24].Size = 0x07;
        CVPRINT("Set standart length for packet 0x99 (<= 7.0.9.0)");
        m_Packets[0x99].Size = 0x1A;
        CVPRINT("Set standart length for packet 0xBA (<= 7.0.9.0)");
        m_Packets[0xBA].Size = 0x06;
        CVPRINT("Set standart length for packet 0xF3 (<= 7.0.9.0)");
        m_Packets[0xF3].Size = 0x18;

        // Already changed in client 7.0.8.2
        CVPRINT("Set standart length for packet 0xF1 (<= 7.0.9.0)");
        m_Packets[0xF1].Size = PACKET_VARIABLE_SIZE;
        CVPRINT("Set standart length for packet 0xF2 (<= 7.0.9.0)");
        m_Packets[0xF2].Size = PACKET_VARIABLE_SIZE;
    }

    if (newClientVersion >= CV_70180)
    {
        CVPRINT("Set new length for packet 0x00 (>= 7.0.18.0)");
        m_Packets[0x00].Size = 0x6A;
    }
    else
    {
        CVPRINT("Set standart length for packet 0x24 (<= 7.0.18.0)");
        m_Packets[0x00].Size = 0x68;
    }
}

int CPacketManager::GetPacketSize(const std::vector<uint8_t> &packet, int &offsetToSize)
{
    if (static_cast<unsigned int>(!packet.empty()) != 0u)
    {
        return m_Packets[packet[0]].Size;
    }

    return 0;
}

void CPacketManager::SendMegaClilocRequests()
{
    if (g_TooltipsEnabled && !m_MegaClilocRequests.empty())
    {
        if (g_Config.ProtocolClientVersion >= CV_500A)
        {
            while (!m_MegaClilocRequests.empty())
            {
                CPacketMegaClilocRequest(m_MegaClilocRequests).Send();
            }
        }
        else
        {
            for (int i : m_MegaClilocRequests)
            {
                CPacketMegaClilocRequestOld(i).Send();
            }
            m_MegaClilocRequests.clear();
        }
    }
}

void CPacketManager::AddMegaClilocRequest(int serial)
{
    for (int item : m_MegaClilocRequests)
    {
        if (item == serial)
        {
            return;
        }
    }

    m_MegaClilocRequests.push_back(serial);
}

void CPacketManager::OnReadFailed()
{
    Info(Network, "OnReadFailed. disconnecting.");
    g_AbyssPacket03First = true;
    g_ConnectionManager.Disconnect();
    // servers that close after a login denial (0x82 then FIN) land here: the
    // connection screen is the active screen and already carries the denial
    // (failed + error code from the packet handler). A bare close without a
    // denial becomes a generic communication problem - either way the player
    // gets the dialog's OK back to the main screen. DisconnectGump here
    // would bury the denial under the in-game notify gump on GS_GAME_BLOCKED
    // and strand the player: its logout action runs on the game screen,
    // which is not the active screen at the login stages.
    if (g_GameState == GS_MAIN_CONNECT || g_GameState == GS_SERVER_CONNECT ||
        g_GameState == GS_GAME_CONNECT || g_GameState == GS_DELETE)
    {
        if (!g_ConnectionScreen.GetConnectionFailed())
        {
            g_ConnectionScreen.SetConnectionFailed(true);
            g_ConnectionScreen.SetErrorCode(8); // "Communication problem."
        }
        return;
    }
    g_Game.DisconnectGump();
}

void CPacketManager::OnPacket()
{
    uint32_t ticks = g_Ticks;
    g_TotalRecvSize += (uint32_t)Size;
    CPacketInfo &info = m_Packets[*Start];
    if (info.save)
    {
#if defined(XUO_WINDOWS) // FIXME: localtime_s (use C++ if possible)
        time_t rawtime;
        struct tm timeinfo;
        char buffer[80];

        time(&rawtime);
        localtime_s(&timeinfo, &rawtime);
        strftime(buffer, sizeof(buffer), "%d-%m-%Y %H:%M:%S", &timeinfo);
        DEBUG(
            Network,
            "--- ^(%d) r(+%zd => %d) %s Server:: %s",
            ticks - g_LastPacketTime,
            Size,
            g_TotalRecvSize,
            buffer,
            info.Name);
#else
        DEBUG(
            Network,
            "--- ^(%d) r(+%zd => %d) Server:: %s",
            ticks - g_LastPacketTime,
            Size,
            g_TotalRecvSize,
            info.Name);
#endif
        DEBUG_DUMP(Network, "RECV:", Start, (int)Size);
    }

    g_LastPacketTime = ticks;
    if (info.Direction != DIR_RECV && info.Direction != DIR_BOTH)
    {
        Info(Network, "message direction invalid: 0x%02X (size=%zd)", *Start, Size);
        //INFO_DUMP(Network, "INVALID-DIR RECV:", Start, (int)Size);
    }
    else
    {
        if (info.Handler != 0)
        {
            Ptr = Start + 1;
            if (info.Size == 0)
            {
                Ptr += 2;
            }
            (this->*(info.Handler))();
        }
    }
}

namespace
{
#if defined(XUO_ASSISTANT)
// The dead body graphics the client treats as dead (CGameCharacter::IsDead)
bool dead_body_graphic(uint16_t graphic)
{
    return (
        IN_RANGE(graphic, 0x0192, 0x0193) || /*dead h_male, h_female*/
        IN_RANGE(graphic, 0x025F, 0x0260) || /*dead elf h_male1, h_female1*/
        IN_RANGE(graphic, 0x02B6, 0x02B7) || /*dead gargoyle_male, gargoyle_female*/
        0);
}
#endif

} // namespace

#define PACKET_HANDLER(name) void CPacketManager::Handle##name()

PACKET_HANDLER(LoginError)
{
    if (g_GameState == GS_MAIN_CONNECT || g_GameState == GS_SERVER_CONNECT ||
        g_GameState == GS_GAME_CONNECT)
    {
        g_ConnectionScreen.SetConnectionFailed(true);
        g_ConnectionScreen.SetErrorCode(ReadUInt8());
        // Pre-2.0 (PktH_0x82_LoginDenied, 0x461290) shows the denial over the
        // login screen and keeps the socket; the retry from the main screen
        // reuses the live connection (Connect() is idempotent while
        // connected). Modern clients get a fresh socket per attempt.
        if (g_Config.ProtocolClientVersion >= CV_200)
        {
            g_ConnectionManager.Disconnect();
        }
    }
}

PACKET_HANDLER(ServerList)
{
    g_ServerList.ParsePacket(*this);
}

// 0x81: pre-2.0 server list. The 1998 dispatcher frames it as a dynamic
// packet (size-table entry 0x8000 at 0x4ae18c), matching the variable-size
// row above. A 2.0+ server never sends it; the handler no-ops for modern
// clients so a stray frame cannot hijack the screen flow.
PACKET_HANDLER(LegacyServerList)
{
    if (g_Config.ProtocolClientVersion >= CV_200)
    {
        return;
    }
    g_ServerList.ParseLegacyPacket(*this);
}

PACKET_HANDLER(RelayServer)
{
    memset(&g_SelectedCharName[0], 0, sizeof(g_SelectedCharName));
    in_addr addr;
    uint32_t *paddr = (uint32_t *)Ptr;
    Move(4);
#if defined(XUO_WINDOWS)
    addr.S_un.S_addr = *paddr;
#else
    addr.s_addr = *paddr;
#endif
    char relayIP[30] = { 0 };
    memcpy(&relayIP[0], inet_ntoa(addr), 29);
    int relayPort = ReadUInt16BE();
    g_Game.RelayServer(relayIP, relayPort, Ptr);
    g_PacketLoginComplete = false;
    g_CurrentMap = 0;
}

PACKET_HANDLER(CharacterList)
{
    HandleResendCharacterList();
    const auto locCount = ReadUInt8();
    g_CityList.Clear();
    if (g_Config.ProtocolClientVersion >= CV_70130)
    {
        for (int i = 0; i < locCount; i++)
        {
            CCityItemNew *city = new CCityItemNew();
            city->LocationIndex = ReadUInt8();
            city->Name = ReadString(32);
            city->Area = ReadString(32);
            city->X = ReadUInt32BE();
            city->Y = ReadUInt32BE();
            city->Z = ReadUInt32BE();
            city->MapIndex = ReadUInt32BE();
            city->Cliloc = ReadUInt32BE();
            Move(4);
            g_CityList.AddCity(city);
        }
    }
    else
    {
        for (int i = 0; i < locCount; i++)
        {
            CCityItem *city = new CCityItem();
            city->LocationIndex = ReadUInt8();
            city->Name = ReadString(31);
            city->Area = ReadString(31);
            city->InitCity();
            g_CityList.AddCity(city);
        }
    }

    // Feature-flag dword: absent from the pre-2.0 packet - the 1998 handler
    // (0x460b80) stops after the location records. Zero it so the derived
    // feature bits (single slot / popups / paperdoll books) stay off, as in
    // the 1998 client.
    if (g_Config.ProtocolClientVersion < CV_200)
    {
        g_ClientFlag = 0;
    }
    else
    {
        g_ClientFlag = ReadUInt32BE();
    }
    g_CharacterList.SingleSlot = (g_ClientFlag & CLF_ONE_CHARACTER_SLOT) != 0;
    //g_SendLogoutNotification = (g_ClientFlag & LFF_RE) != 0;
    g_PopupEnabled = (g_ClientFlag & CLF_CONTEXT_MENU) != 0;
    g_TooltipsEnabled = ((g_ClientFlag & CLF_PALADIN_NECROMANCER_TOOLTIPS) != 0) &&
                        (g_Config.ProtocolClientVersion >= CV_308Z);
    g_PaperdollBooks = (g_ClientFlag & CLF_PALADIN_NECROMANCER_TOOLTIPS) != 0;
    g_Pal_Necro_Creation = (g_ClientFlag & CLF_PALADIN_NECROMANCER_TOOLTIPS) != 0;
    g_CharacterListScreen.UpdateContent();
}

PACKET_HANDLER(ResendCharacterList)
{
    g_Game.InitScreen(GS_CHARACTER);

    int numSlots = ReadInt8();
    if (*Start == 0x86)
    {
        Info(Network, "resend chars");
    }
    else
    {
        Info(Network, "chars");
    }

    g_CharacterList.Clear();
    g_CharacterList.Count = numSlots;

    int autoPos = -1;
    const bool autoLogin = g_MainScreen.m_AutoLogin->Checked;
    bool haveCharacter = false;
    if (numSlots == 0)
    {
        Warning(Network, "no slots in character list");
    }
    else
    {
        int selectedPos = -1;
        for (int i = 0; i < numSlots; i++)
        {
            const auto name = ReadString(30);
            Move(30);
            if (!name.empty())
            {
                haveCharacter = true;
                g_CharacterList.SetName(i, name);
                if (autoLogin && autoPos == -1 && AutoLoginNameExists(name))
                {
                    autoPos = i;
                }

                if (name == g_CharacterList.LastCharacterName)
                {
                    g_CharacterList.Selected = i;
                    if (autoLogin && selectedPos == -1)
                    {
                        selectedPos = i;
                    }
                }
            }
            Info(Network, "%d: %s (%zd)", i, name.c_str(), name.length());
        }

        if (autoLogin && autoPos == -1)
        {
            autoPos = selectedPos;
        }
    }

    if (autoLogin && (numSlots != 0) && g_Ticks >= g_PacketManager.LoginDelayUntil)
    {
        if (autoPos == -1)
        {
            autoPos = 0;
        }

        g_CharacterList.Selected = autoPos;
        if (g_CharacterList.GetName(autoPos).length() != 0u)
        {
            g_Game.CharacterSelection(autoPos);
        }
    }

    if (*Start == 0x86)
    {
        g_CharacterListScreen.UpdateContent();
    }

    if (!haveCharacter)
    {
        g_Game.InitScreen(GS_PROFESSION_SELECT);
    }
}

PACKET_HANDLER(LoginComplete)
{
#if defined(XUO_ASSISTANT)
    // the assistant's connected handshake opens here: EnterWorld marks the
    // assistant connected; the disconnect reset lives in the frame tick
    // (AssistantWindow_FrameTick)
    xuoassist::g_Connected = true;
#endif
    g_PacketLoginComplete = true;
    g_PacketManager.LoginDelayUntil = 0;
    g_Game.LoginComplete(false);
}

PACKET_HANDLER(UpdateName)
{
    if (g_World == nullptr)
    {
        return;
    }

    if (Size - Pos() < 64)
    {
        return;
    }

    const uint32_t serial = ReadUInt32BE();
    const astr_t name = ReadString(60);
    if (name.empty())
    {
        return;
    }

    CGameObject *obj = g_World->FindWorldObject(serial);
    if (obj != nullptr)
    {
        obj->SetName(name);
        if (obj->NPC)
        {
            obj->GenerateObjectHandlesTexture(wstr_from(name));
        }
    }
}

PACKET_HANDLER(DisplayWaypoint)
{
    if (g_World == nullptr)
    {
        return;
    }

    CWaypoint waypoint;
    waypoint.Serial = ReadUInt32BE();
    waypoint.X = ReadUInt16BE();
    waypoint.Y = ReadUInt16BE();
    waypoint.Z = ReadInt8();
    waypoint.MapIndex = ReadUInt8();
    waypoint.Type = ReadUInt16BE();
    waypoint.IgnoreObject = ReadUInt16BE() != 0;
    waypoint.Cliloc = ReadUInt32BE();
    waypoint.Name = ReadWStringLE();
    if (waypoint.Name.empty() && waypoint.Cliloc != 0u)
    {
        waypoint.Name = g_ClilocManager.Cliloc(g_Language)->GetW(waypoint.Cliloc, true);
    }
    g_Waypoints.Add(waypoint);
}

PACKET_HANDLER(RemoveWaypoint)
{
    if (g_World == nullptr)
    {
        return;
    }

    g_Waypoints.Remove(ReadUInt32BE());
}

PACKET_HANDLER(LoginDelay)
{
    if (g_GameState == GS_GAME)
    {
        return;
    }

    // The server sends a re-login cooldown in tenths of a minute worth of
    // seconds: [delay-1..delay] * 10. Park the upper bound as a ticks gate so
    // the automatic character selection waits the requested interval before
    // retrying the login sequence.
    const uint8_t delay = ReadUInt8();
    g_PacketManager.LoginDelayUntil = g_Ticks + (uint32_t)delay * 10 * 1000;
}

PACKET_HANDLER(SetTime)
{
    g_ServerTimeHour = ReadUInt8();
    g_ServerTimeMinute = ReadUInt8();
    g_ServerTimeSecond = ReadUInt8();
}

PACKET_HANDLER(EnterWorld)
{
    uint32_t serial = ReadUInt32BE();
    ConfigSerial = serial;
    bool loadConfig = false;

#if defined(XUO_ASSISTANT)
    // the assistant session init runs before the client tears down the previous
    // world: the helper's autostart gate reads the pre-enter world state
    xuoassist::AssistantOnEnterWorld(serial);
#endif

    if (g_World != nullptr)
    {
        Warning(Network, "duplicate enter world message");
        g_Game.SaveLocalConfig(g_PacketManager.ConfigSerial);
        ConfigSerial = g_PlayerSerial;
        g_ConfigLoaded = false;
        loadConfig = true;
    }

    g_Game.ClearWorld();

    g_World = new CGameWorld(serial);

    Move(4); //unused

    if (strlen(g_SelectedCharName) != 0u)
    {
        g_Player->SetName(g_SelectedCharName);
    }

    g_Player->Graphic = ReadUInt16BE();
#if defined(XUO_ASSISTANT)
    xuoassist::g_OriginalGraphic = g_Player->Graphic;
    if (dead_body_graphic(g_Player->Graphic) && xuoassist::g_AssistantConfig.NoGrayScreen())
    {
        // the value substituted into the client parse
        g_Player->Graphic = 0x03DB;
        xuoassist::g_OriginalGraphic = 0x03DB;
    }
#endif
    g_Player->OnGraphicChange();

    g_Player->SetX(ReadUInt16BE());
    g_Player->SetY(ReadUInt16BE());
    g_Player->SetZ((char)ReadUInt16BE());
    g_Player->Direction = ReadUInt8();
    /*Move(1); //serverID
	Move(4); //unused
	Move(2); //serverBoundaryX
	Move(2); //serverBoundaryY
	Move(2); //serverBoundaryWidth
	Move(2); //serverBoundaryHeight*/

    g_RemoveRangeXY.X = g_Player->GetX();
    g_RemoveRangeXY.Y = g_Player->GetY();

    g_Player->OffsetX = 0;
    g_Player->OffsetY = 0;
    g_Player->OffsetZ = 0;

    Info(Network, "player 0x%08X entered the world", serial);

    g_MapManager.Reset();

    // the map groups stream through the budgeted Init passes (the game
    // screen re-runs Init(true) per frame): a full synchronous load here
    // would stall packet dispatch on web, where each block can fault to a
    // punctual network fetch
    g_MapManager.Init(true);
    g_MapManager.AddRender(g_Player);

    g_Game.LoadStartupConfig(ConfigSerial);

    g_LastSpellIndex = 1;
    g_LastSkillIndex = 1;

    // Post-EnterWorld asks: the 1998 client sends the 4-byte tip-window ack
    // {0xA7, tip number u16, 1} here, gated on its tips-enabled flag (default
    // on): flag 1, echoing its current tip-number global - 0xFFFF before any
    // tip window arrived (0x457b90; write helpers 0x457570/0x457520). 0xBD
    // did not exist in that client.
    if (g_Config.ProtocolClientVersion < CV_200)
    {
        CPacketTipRequest(0xFFFF, 1).Send();
    }
    else
    {
        CPacketClientVersion(g_Config.ProtocolClientVersionString).Send();
    }

    if (g_Config.ProtocolClientVersion >= CV_200)
    {
        CPacketGameWindowSize().Send();
    }

    if (g_Config.ProtocolClientVersion >= CV_200)
    {
        CPacketLanguage(g_ServerLanguageReport).Send();
    }

    g_Game.Click(g_PlayerSerial);
    CPacketStatusRequest(g_PlayerSerial).Send();

    if (g_Player->IsDead())
    {
        g_Game.ChangeSeason(ST_DESOLATION, DEATH_MUSIC_INDEX);
    }

    if (loadConfig)
    {
        g_Game.LoginComplete(true);
    }
    else
    {
        CServer *server = g_ServerList.GetSelectedServer();
        if (server != nullptr)
        {
            g_Game.CreateTextMessageF(3, 0x0037, "Login confirm to %s", server->Name.c_str());
        }
    }

    if (g_Config.ProtocolClientVersion >= CV_70796)
    {
        CPacketShowPublicHouseContent(g_ConfigManager.ShowHouseContent).Send();
    }
}

PACKET_HANDLER(UpdateHitpoints)
{
    if (g_World == nullptr)
    {
        return;
    }

    uint32_t serial = ReadUInt32BE();
    CGameCharacter *obj = g_World->FindWorldCharacter(serial);
    if (obj == nullptr)
    {
        return;
    }

    obj->MaxHits = ReadUInt16BE();
    obj->Hits = ReadUInt16BE();

    g_GumpManager.UpdateContent(serial, 0, GT_STATUSBAR);
    g_GumpManager.UpdateContent(serial, 0, GT_TARGET_SYSTEM);
#if defined(XUO_ASSISTANT)
    if (serial == g_PlayerSerial)
    {
        xuoassist::g_AssistantEvents->OnTitleRedraw();
    }
    xuoassist::g_AssistantEvents->OnMapUpdate(serial);
#endif
}

PACKET_HANDLER(UpdateMana)
{
    if (g_World == nullptr)
    {
        return;
    }

    uint32_t serial = ReadUInt32BE();

    CGameCharacter *obj = g_World->FindWorldCharacter(serial);
    if (obj == nullptr)
    {
        return;
    }

    obj->MaxMana = ReadUInt16BE();
    obj->Mana = ReadUInt16BE();
    g_GumpManager.UpdateContent(serial, 0, GT_STATUSBAR);
#if defined(XUO_ASSISTANT)
    if (serial == g_PlayerSerial)
    {
        xuoassist::g_AssistantEvents->OnTitleRedraw();
    }
    xuoassist::g_AssistantEvents->OnMapUpdate(serial);
#endif
}

PACKET_HANDLER(UpdateStamina)
{
    if (g_World == nullptr)
    {
        return;
    }

    uint32_t serial = ReadUInt32BE();

    CGameCharacter *obj = g_World->FindWorldCharacter(serial);
    if (obj == nullptr)
    {
        return;
    }

    obj->MaxStam = ReadUInt16BE();
    obj->Stam = ReadUInt16BE();
    g_GumpManager.UpdateContent(serial, 0, GT_STATUSBAR);
#if defined(XUO_ASSISTANT)
    if (serial == g_PlayerSerial)
    {
        xuoassist::g_AssistantEvents->OnTitleRedraw();
    }
    xuoassist::g_AssistantEvents->OnMapUpdate(serial);
#endif
}

PACKET_HANDLER(MobileAttributes)
{
    if (g_World == nullptr)
    {
        return;
    }

    uint32_t serial = ReadUInt32BE();

    CGameCharacter *obj = g_World->FindWorldCharacter(serial);

    if (obj == nullptr)
    {
        return;
    }

    obj->MaxHits = ReadUInt16BE();
    obj->Hits = ReadUInt16BE();

    obj->MaxMana = ReadUInt16BE();
    obj->Mana = ReadUInt16BE();

    obj->MaxStam = ReadUInt16BE();
    obj->Stam = ReadUInt16BE();

    g_GumpManager.UpdateContent(serial, 0, GT_STATUSBAR);
    g_GumpManager.UpdateContent(serial, 0, GT_TARGET_SYSTEM);
#if defined(XUO_ASSISTANT)
    if (serial == g_PlayerSerial)
    {
        xuoassist::g_AssistantEvents->OnTitleRedraw();
    }
    xuoassist::g_AssistantEvents->OnMapUpdate(serial);
#endif
}

PACKET_HANDLER(NewHealthbarUpdate)
{
    if (g_World == nullptr)
    {
        return;
    }

    if (*Start == 0x16 && g_Config.ProtocolClientVersion < CV_500A)
    {
        return;
    }

    uint32_t serial = ReadUInt32BE();
    CGameCharacter *obj = g_World->FindWorldCharacter(serial);
    if (obj == nullptr)
    {
        return;
    }

    uint16_t count = ReadUInt16BE();
    for (int i = 0; i < count; i++)
    {
        uint16_t type = ReadUInt16BE();
        uint8_t enable = ReadUInt8(); //enable/disable
        uint8_t flags = obj->GetFlags();
        if (type == 1) //Poison, enable as poisonlevel + 1
        {
            uint8_t poisonFlag = 0x04;
            if (enable != 0u)
            {
                if (g_Config.ProtocolClientVersion >= CV_7000)
                {
                    obj->SA_Poisoned = true;
                }
                else
                {
                    flags |= poisonFlag;
                }
            }
            else
            {
                if (g_Config.ProtocolClientVersion >= CV_7000)
                {
                    obj->SA_Poisoned = false;
                }
                else
                {
                    flags &= ~poisonFlag;
                }
            }
        }
        else if (type == 2) //Yellow hits
        {
            if (enable != 0u)
            {
                flags |= 0x08;
            }
            else
            {
                flags &= ~0x08;
            }
        }
        else if (type == 3) //Red?
        {
        }

        obj->SetFlags(flags);
    }

    g_GumpManager.UpdateContent(serial, 0, GT_STATUSBAR);
#if defined(XUO_ASSISTANT)
    if (serial == g_PlayerSerial)
    {
        xuoassist::g_AssistantEvents->OnTitleRedraw();
    }
#endif
}

PACKET_HANDLER(UpdatePlayer)
{
    if (g_World == nullptr)
    {
        return;
    }

    uint32_t serial = ReadUInt32BE();
    uint16_t graphic = ReadUInt16BE();
    uint8_t graphicIncrement = ReadUInt8();
    uint16_t color = ReadUInt16BE();
    uint8_t flags = ReadUInt8();
    uint16_t x = ReadUInt16BE();
    uint16_t y = ReadUInt16BE();
    uint16_t serverID = ReadUInt16BE();
    uint8_t direction = ReadUInt8();
    char z = ReadUInt8();

#if defined(XUO_ASSISTANT)
    // the assistant edits the values the client applies (morph /
    // the assistant edits the values the client applies (morph /
    // no-gray-screen) and
    // tracks the alive -> dead transition for its corpse marker
    if (serial == g_PlayerSerial && dead_body_graphic(graphic))
    {
        if (xuoassist::g_AssistantConfig.NoGrayScreen())
        {
            graphic = 0x03DB;
            graphicIncrement = 0;
        }

        // only the corpse stamp is transition-gated; the patch above fires on
        // every packet carrying a dead-body graphic
        if (!g_Player->IsDead())
        {
            xuoassist::g_LastPlayerCorpsePosition =
                xuoassist::CPoint2Di(g_Player->GetX(), g_Player->GetY());
            xuoassist::g_LastPlayerDeadTimer =
                g_Ticks + 300000; // ms: g_Ticks is SDL_GetTicks (Main.cpp), 5 min
        }
    }

    if (xuoassist::g_MorphGraphic != 0u)
    {
        graphic = xuoassist::g_MorphGraphic;
    }
#endif

    // Invert character wakthrough bit.
    // Pre-2.0.0 servers send the flag byte in the polarity the client stores
    // it (the 1998 client keeps the byte raw, no 0x10 walk-through flip).
    if (g_Config.ProtocolClientVersion >= CV_200)
    {
        flags ^= 0x10;
    }
    // The rest of the 1998 behavior (packet hue applied through the hue
    // sanitizer, walk queue cleared on the forced reposition) is already the
    // unconditional CGameWorld::UpdatePlayer path below (FixColor + the
    // g_Walker.DenyWalk(-1, -1, -1, -1) reset), so no further gate is needed.

    Info(
        Network,
        "0x%08X 0x%04X %i 0x%04X 0x%02X %i %i %i %i %i",
        serial,
        graphic,
        graphicIncrement,
        color,
        flags,
        x,
        y,
        serverID,
        direction,
        z);
    g_World->UpdatePlayer(
        serial, graphic, graphicIncrement, color, flags, x, y, serverID, direction, z);
}

PACKET_HANDLER(CharacterStatus)
{
    if (g_World == nullptr)
    {
        return;
    }

    const uint32_t serial = ReadUInt32BE();
    CGameCharacter *obj = g_World->FindWorldCharacter(serial);
    if (obj == nullptr)
    {
        return;
    }

    auto name = ReadString(30);
    obj->SetName(name);

    obj->Hits = ReadUInt16BE();
    obj->MaxHits = ReadUInt16BE();
    obj->CanChangeName = (ReadUInt8() != 0);
    const uint8_t flag = ReadUInt8();
    if (flag > 0)
    {
        obj->Gender = ReadUInt8() == 0 ? GENDER_MALE : GENDER_FEMALE;
        if (serial == g_PlayerSerial)
        {
            const auto newStr = ReadUInt16BE();
            const auto newDex = ReadUInt16BE();
            const auto newInt = ReadUInt16BE();

            if (g_ConfigManager.StatReport && (g_Player->Str != 0))
            {
                const auto currentStr = g_Player->Str;
                const auto currentDex = g_Player->Dex;
                const auto currentInt = g_Player->Int;

                const auto deltaStr = newStr - currentStr;
                const auto deltaDex = newDex - currentDex;
                const auto deltaInt = newInt - currentInt;

                char str[64] = { 0 };
                if (deltaStr != 0)
                {
                    sprintf_s(
                        str, "Your strength has changed by %d.  It is now %d.", deltaStr, newStr);
                    g_Game.CreateTextMessage(TT_SYSTEM, 0, 3, 0x0170, str);
                }

                if (deltaDex != 0)
                {
                    sprintf_s(
                        str, "Your dexterity has changed by %d.  It is now %d.", deltaDex, newDex);
                    g_Game.CreateTextMessage(TT_SYSTEM, 0, 3, 0x0170, str);
                }

                if (deltaInt != 0)
                {
                    sprintf_s(
                        str,
                        "Your intelligence has changed by %d.  It is now %d.",
                        deltaInt,
                        newInt);
                    g_Game.CreateTextMessage(TT_SYSTEM, 0, 3, 0x0170, str);
                }
            }

            g_Player->Str = newStr;
            g_Player->Dex = newDex;
            g_Player->Int = newInt;

            g_Player->Stam = ReadUInt16BE();
            g_Player->MaxStam = ReadUInt16BE();
            g_Player->Mana = ReadUInt16BE();
            g_Player->MaxMana = ReadUInt16BE();
            g_Player->Gold = ReadUInt32BE();
            // Pre-2.0.0 wire: two u16s follow the gold u32. Assigning weight
            // then armor is inferred — the 1998 handler stores both into
            // anonymous status fields and their identities are not recoverable
            // from it.
            if (g_Config.ProtocolClientVersion < CV_200)
            {
                g_Player->Weight = ReadInt16BE();
                g_Player->Armor = ReadInt16BE();
            }
            else
            {
                g_Player->Armor = ReadInt16BE();
                g_Player->Weight = ReadInt16BE(); //+64
            }

            // The extended flag blocks (>= 5) do not exist on the pre-2.0.0
            // wire; a legacy frame never carries those bits, so treat them as
            // absent and keep the derived max-weight instead of reading on.
            if (flag >= 5 && g_Config.ProtocolClientVersion >= CV_200)
            {
                g_Player->MaxWeight = ReadInt16BE(); //unpack16(buf + 66);
                auto race = ReadUInt8();
                if (race == 0u)
                {
                    race = 1;
                }
                g_Player->Race = (RACE_TYPE)race;
            }
            else
            {
                if (g_Config.ProtocolClientVersion >= CV_500A)
                {
                    g_Player->MaxWeight = 7 * (g_Player->Str / 2) + 40;
                }
                else
                {
                    g_Player->MaxWeight = (g_Player->Str * 4) + 25;
                }
            }

            if (flag >= 3)
            {
                g_Player->StatsCap = ReadUInt16BE();
                g_Player->Followers = ReadUInt8();
                g_Player->MaxFollowers = ReadUInt8();
            }

            if (flag >= 4)
            {
                g_Player->FireResistance = ReadInt16BE();
                g_Player->ColdResistance = ReadInt16BE();
                g_Player->PoisonResistance = ReadInt16BE();
                g_Player->EnergyResistance = ReadInt16BE();
                g_Player->Luck = ReadInt16BE();
                g_Player->MinDamage = ReadInt16BE();
                g_Player->MaxDamage = ReadInt16BE();
                g_Player->TithingPoints = ReadUInt32BE();
            }

            if (flag >= 6)
            {
                // the flag-6 block is not length-prefixed
                // on the wire, so guard each read against a short frame
                // instead of consuming whatever trailing bytes remain.
                const auto readExt = [this]() -> int16_t
                { return (Size - Pos() >= 2) ? ReadInt16BE() : 0; };
                g_Player->MaxPhysicalResistance = readExt();
                g_Player->MaxFireResistance = readExt();
                g_Player->MaxColdResistance = readExt();
                g_Player->MaxPoisonResistance = readExt();
                g_Player->MaxEnergyResistance = readExt();
                g_Player->DefenceChance = readExt();
                g_Player->MaxDefenceChance = readExt();
                g_Player->AttackChance = readExt();
                g_Player->WeaponSpeed = readExt();
                g_Player->WeaponDamage = readExt();
                g_Player->LowerRegCost = readExt();
                g_Player->SpellDamage = readExt();
                g_Player->CastRecovery = readExt();
                g_Player->CastSpeed = readExt();
                g_Player->LowerManaCost = readExt();
            }

            if (!g_ConnectionScreen.GetCompleted() && g_PacketLoginComplete)
            {
                g_Game.LoginComplete(false);
            }
        }
    }

    g_GumpManager.UpdateContent(serial, 0, GT_STATUSBAR);
    g_GumpManager.UpdateContent(serial, 0, GT_TARGET_SYSTEM);
#if defined(XUO_ASSISTANT)
    xuoassist::g_AssistantEvents->OnMapUpdate(serial);
    if (flag > 0 && serial == g_PlayerSerial)
    {
        xuoassist::g_AssistantEvents->OnSkillsRefreshed();
        xuoassist::g_AssistantEvents->OnTitleRedraw();
    }
    if (serial == xuoassist::g_LastStatusRequest)
    {
        xuoassist::g_LastStatusRequest = 0;
        xuoassist::g_LastStatusObject = serial;
    }
    xuoassist::g_AssistantEvents->OnInspectorUpdate(serial);
#endif
}

PACKET_HANDLER(UpdateItem)
{
    if (g_World == nullptr)
    {
        return;
    }

    uint32_t serial = ReadUInt32BE();

    if (serial == g_PlayerSerial)
    {
        return;
    }

    UPDATE_GAME_OBJECT_TYPE updateType = UGOT_ITEM;
    uint16_t count = 0;
    uint8_t graphicIncrement = 0;
    uint8_t direction = 0;
    uint16_t color = 0;
    uint8_t flags = 0;

    if ((serial & 0x80000000) != 0u)
    {
        serial &= 0x7FFFFFFF;
        count = 1;
    }

    uint16_t graphic = ReadUInt16BE();

    if (g_Config.TheAbyss && (graphic & 0x7FFF) == 0x0E5C)
    {
        return;
    }

    if ((graphic & 0x8000) != 0)
    {
        graphic &= 0x7FFF;
        graphicIncrement = ReadUInt8();
    }

    if (count != 0u)
    {
        count = ReadUInt16BE();
    }
    else
    {
        count++;
    }

    uint16_t x = ReadUInt16BE();

    if ((x & 0x8000) != 0)
    {
        x &= 0x7FFF;
        direction = 1;
    }

    uint16_t y = ReadUInt16BE();

    if ((y & 0x8000) != 0)
    {
        y &= 0x7FFF;
        color = 1;
    }

    if ((y & 0x4000) != 0)
    {
        y &= 0x3FFF;
        flags = 1;
    }

    if (direction != 0u)
    {
        direction = ReadUInt8();
    }

    char z = ReadUInt8();

    if (color != 0u)
    {
        color = ReadUInt16BE();
    }

    if (flags != 0u)
    {
        flags = ReadUInt8();
    }

    if (graphic >= 0x4000)
    {
        //graphic += 0xC000;
        //updateType = UGOT_NEW_ITEM;
        updateType = UGOT_MULTI;
    }

    g_World->UpdateGameObject(
        serial,
        graphic,
        graphicIncrement,
        count,
        x,
        y,
        z,
        direction,
        color,
        flags,
        count,
        updateType,
        1);
}

PACKET_HANDLER(UpdateItemSA)
{
    if (g_World == nullptr)
    {
        return;
    }

    Move(2);
    UPDATE_GAME_OBJECT_TYPE updateType = (UPDATE_GAME_OBJECT_TYPE)ReadUInt8();
    uint32_t serial = ReadUInt32BE();
    uint16_t graphic = ReadUInt16BE();
    uint8_t graphicIncrement = ReadUInt8();
    uint16_t count = ReadUInt16BE();
    uint16_t unknown = ReadUInt16BE();
    uint16_t x = ReadUInt16BE();
    uint16_t y = ReadUInt16BE();
    uint8_t z = ReadUInt8();
    uint8_t direction = ReadUInt8();
    uint16_t color = ReadUInt16BE();
    uint8_t flags = ReadUInt8();
    uint16_t unknown2 = ReadUInt16BE();

    if (serial != g_PlayerSerial)
    {
        g_World->UpdateGameObject(
            serial,
            graphic,
            graphicIncrement,
            count,
            x,
            y,
            z,
            direction,
            color,
            flags,
            unknown,
            updateType,
            unknown2);
    }
    else if (*Start == 0xF7)
    { // packet 0xF7 routes the player to dedicated handling
        g_World->UpdatePlayer(
            serial, graphic, graphicIncrement, color, flags, x, y, 0 /*serverID*/, direction, z);
    }
}

PACKET_HANDLER(UpdateObject)
{
    if (g_World == nullptr)
    {
        return;
    }

    uint32_t serial = ReadUInt32BE();
    uint16_t graphic = ReadUInt16BE();
    uint16_t x = ReadUInt16BE();
    uint16_t y = ReadUInt16BE();
    uint8_t z = ReadUInt8();
    uint8_t direction = ReadUInt8();
    uint16_t color = ReadUInt16BE();
    uint8_t flags = ReadUInt8();
    uint8_t notoriety = ReadUInt8();
    // Pre-2.0.0 wire: the 0x78 header framing here is unchanged for legacy
    // servers — the 1998 client reads the same 16 payload bytes (z, direction,
    // hue u16, flags, notoriety) and starts the equipment entries at
    // payload+16, so no legacy gate is needed. The entry hue rule below
    // (bit 15 = hue follows) is the only era difference, and the
    // ProtocolClientVersion >= CV_70331 gate already resolves to that legacy
    // bit-15 branch for any client below 7.0.33 (1.25.32 included).
    bool oldDead = false;

    if (serial == g_PlayerSerial)
    {
#if defined(XUO_ASSISTANT)
        // the assistant tracks the body and edits the packet (morph /
        // no-gray-screen) and tracks the alive -> dead transition for its
        // corpse marker. NOTE: the patch offset Start + 7 lands on the X
        // field of the 0x78 layout (id 1, serial 4, graphic 2, x) - the
        // client never reads those bytes back (the parsed x/y are unused on
        // the player path), so the write stays an in-place edit and the
        // graphic mirror keeps the real packet value.
        xuoassist::g_OriginalGraphic = graphic;

        if (xuoassist::g_MorphGraphic != 0u)
        {
            pack16(Start + 7, xuoassist::g_MorphGraphic);
        }

        if (g_Player != nullptr && dead_body_graphic(graphic))
        {
            if (xuoassist::g_AssistantConfig.NoGrayScreen())
            {
                xuoassist::g_OriginalGraphic = 0x03DB;
            }
            pack16(Start + 7, 0x03DB);

            // only the corpse stamp is transition-gated; the patch above fires
            // on every packet carrying a dead-body graphic
            if (!g_Player->IsDead())
            {
                xuoassist::g_LastPlayerCorpsePosition =
                    xuoassist::CPoint2Di(g_Player->GetX(), g_Player->GetY());
                xuoassist::g_LastPlayerDeadTimer =
                    g_Ticks + 300000; // ms: g_Ticks is SDL_GetTicks (Main.cpp), 5 min
            }
        }
#endif

        if (g_Player != nullptr)
        {
#if defined(XUO_ASSISTANT)
            // xuoassist CGameObject::OnChangeFlags: the stealth step counter
            // resets when the player's hidden flag flips
            if ((g_Player->GetFlags() & 0x80) != (flags & 0x80))
            {
                g_Player->StealthSteps = 0;
            }
#endif
            const bool updateStatusbar = (g_Player->GetFlags() != flags);
            oldDead = g_Player->IsDead();
            g_Player->Graphic = graphic;
            g_Player->OnGraphicChange(1000);
            g_Player->Color = g_ColorManager.FixColor(color);
            g_Player->SetFlags(flags);
            if (updateStatusbar)
            {
                g_GumpManager.UpdateContent(serial, 0, GT_STATUSBAR);
            }
        }
    }
    else
    {
        g_World->UpdateGameObject(
            serial, graphic, 0, 0, x, y, z, direction, color, flags, 0, UGOT_ITEM, 1);
    }

    CGameObject *obj = g_World->FindWorldObject(serial);
    if (obj == nullptr)
    {
        return;
    }

    obj->ClearNotOpenedItems();
    if (obj->NPC)
    {
#if defined(XUO_ASSISTANT)
        // the client handler stores the notoriety byte; the assistant asks
        // the server for the status of characters it knows nothing about
        xuoassist::g_AssistantEvents->OnInspectorUpdate(serial);

        if (((CGameCharacter *)obj)->MaxHits == 0)
        {
            xuoassist::g_Assistant.GetStatus(serial);
        }
#endif
        ((CGameCharacter *)obj)->Notoriety = notoriety;
        g_GumpManager.UpdateContent(serial, 0, GT_PAPERDOLL);
    }

    if (*Start != 0x78)
    {
        Move(6);
    }

    uint32_t itemSerial = ReadUInt32BE();
    while (itemSerial != 0 && !IsEOF())
    {
        uint16_t itemGraphic = ReadUInt16BE();
        uint8_t layer = ReadUInt8();
        uint16_t itemColor = 0;

        if (g_Config.ProtocolClientVersion >= CV_70331)
        {
            itemColor = ReadUInt16BE();
        }
        else if ((itemGraphic & 0x8000) != 0)
        {
            itemGraphic &= 0x7FFF;
            itemColor = ReadUInt16BE();
        }

#if defined(XUO_ASSISTANT)
        if (layer == OL_BACKPACK && obj->IsPlayer())
        {
            xuoassist::g_Backpack = itemSerial;
        }

        xuoassist::g_AssistantEvents->OnInspectorUpdate(itemSerial);
#endif

        CGameItem *item = g_World->GetWorldItem(itemSerial);
        item->MapIndex = g_CurrentMap;
        item->Graphic = itemGraphic;
        item->Color = g_ColorManager.FixColor(itemColor);

        g_World->PutEquipment(item, obj, layer);
        item->OnGraphicChange();
        TRACE(Network, "\t0x%08X:%04X [%d] %04X", item->Serial, item->Graphic, layer, item->Color);
        g_World->MoveToTop(item);
        itemSerial = ReadUInt32BE();
    }

    if (obj->IsPlayer())
    {
        if (oldDead != g_Player->IsDead())
        {
            if (g_Player->IsDead())
            {
                g_Game.ChangeSeason(ST_DESOLATION, DEATH_MUSIC_INDEX);
            }
            else
            {
                g_Game.ChangeSeason(g_OldSeason, g_OldSeasonMusic);
            }
        }

        g_GumpManager.UpdateContent(serial, 0, GT_PAPERDOLL);
        g_Player->UpdateAbilities();
    }
}

PACKET_HANDLER(EquipItem)
{
    if (g_World == nullptr)
    {
        return;
    }

    const uint32_t serial = ReadUInt32BE();
    const uint16_t graphic = ReadUInt16BE();
    Move(1); // probably padding
    const uint8_t layer = ReadUInt8();
    const uint32_t containerSerial = ReadUInt32BE();
    const uint16_t color = ReadUInt16BE();

#if defined(XUO_ASSISTANT)
    // the client handler equips the item into its container; the assistant
    // tracks the player's backpack serial and refreshes its inspector
    if (layer == OL_BACKPACK && containerSerial == g_PlayerSerial)
    {
        xuoassist::g_Backpack = serial;
    }

    xuoassist::g_AssistantEvents->OnInspectorUpdate(serial);
#endif

    CGameItem *obj = g_World->GetWorldItem(serial);
    if (obj == nullptr)
    {
        // unknown serial: the 1998 client synthesizes the item here; crossuo
        // cannot, so skip instead of dereferencing null (version-neutral)
        return;
    }
    obj->MapIndex = g_CurrentMap;
    if ((obj->Graphic != 0u) && obj->Layer != OL_BACKPACK)
    {
        obj->Clear();
    }
    // Pre-2.0.0 wire: the only difference from the modern packet is the
    // graphic mask (&0x3FFF); the sanitized hue is applied in both eras.
    if (g_Config.ProtocolClientVersion < CV_200)
    {
        obj->Graphic = graphic & 0x3FFF;
        obj->Color = g_ColorManager.FixColor(color);
    }
    else
    {
        obj->Graphic = graphic;
        obj->Color = g_ColorManager.FixColor(color);
    }
    if (obj->Container != 0xFFFFFFFF)
    {
        g_GumpManager.UpdateContent(obj->Container, 0, GT_CONTAINER);
        g_GumpManager.UpdateContent(obj->Container, 0, GT_PAPERDOLL);
    }

    TRACE(
        Network,
        "player:%08x equip item:%08x into container:%08x layer:%02x",
        g_PlayerSerial,
        serial,
        containerSerial,
        layer);
    g_World->PutEquipment(obj, containerSerial, layer);
    obj->OnGraphicChange();
    if (g_NewTargetSystem.Serial == serial)
    {
        g_NewTargetSystem.Serial = 0;
    }

    if (layer >= OL_BUY_RESTOCK && layer <= OL_SELL)
    {
        obj->Clear();
    }
    else if (layer < OL_MOUNT)
    {
        g_GumpManager.UpdateContent(containerSerial, 0, GT_PAPERDOLL);
    }

    if (containerSerial == g_PlayerSerial && (layer == OL_1_HAND || layer == OL_2_HAND))
    {
        g_Player->UpdateAbilities();
    }
}

PACKET_HANDLER(UpdateContainedItem)
{
    if (g_World == nullptr)
    {
        return;
    }

    const uint32_t serial = ReadUInt32BE();
    const uint16_t graphic = ReadUInt16BE();
    const uint8_t graphicIncrement = ReadUInt8();
    uint16_t count = ReadUInt16BE();
    if (count == 0)
    {
        count = 1; // a zero amount renders as 1
    }
    const uint16_t x = ReadUInt16BE();
    const uint16_t y = ReadUInt16BE();
    if (g_Config.ProtocolClientVersion >= CV_6017)
    {
        Move(1); // Grid Location?
    }

    const uint32_t containerSerial = ReadUInt32BE();
    const uint16_t color = ReadUInt16BE();

    if (IS_MOBILE(containerSerial))
    {
        // RunUO/ServUO send 0x6F SecureTrading SECURE_TRADE_CHANGE before any SECURE_TRADE_OPEN
        // with mobs as the container serial followed by items packets
        // See: https://github.com/ServUO/ServUO/blob/c4a4e62b61b2d9753abb8b9d66b90021d6f120db/Server/SecureTrade.cs#L32-L52
        // and: https://github.com/ServUO/ServUO/blob/c4a4e62b61b2d9753abb8b9d66b90021d6f120db/Server/SecureTrade.cs#L54-L92
        // based on the working implementation (as per POL and Sphere)
        // Need check OSI packets on starting trade and adding second item to it

        return;
    }

    TRACE(
        Network,
        "update container:%08x item:%08x graphic:%04x %04x count:%d x:%d y:%d color:%04x",
        containerSerial,
        serial,
        graphic,
        graphicIncrement,
        count,
        x,
        y,
        color);

    g_World->UpdateContainedItem(
        serial, graphic, graphicIncrement, count, x, y, containerSerial, color);
}

PACKET_HANDLER(UpdateContainedItems)
{
    if (g_World == nullptr)
    {
        return;
    }

    const uint16_t itemsCount = ReadUInt16BE();
    // Per-entry byte length: serial u32 + graphic u16 + increment u8 + count
    // u16 + x u16 + y u16 + container u32 + color u16, plus the grid byte on
    // the 6.0.1.7 wire. Entries are listed up front, so a frame shorter than
    // its own count is malformed; the walk stops instead of applying the
    // zero-filled entries the refused reads would produce.
    const size_t entrySize = (g_Config.ProtocolClientVersion >= CV_6017) ? 20 : 19;
    for (int i = 0; i < itemsCount; i++)
    {
        if (IsEOF() || Size - Pos() < entrySize)
        {
            break;
        }

        const uint32_t serial = ReadUInt32BE();
        const uint16_t graphic = ReadUInt16BE();
        const uint8_t graphicIncrement = ReadUInt8();
        uint16_t count = ReadUInt16BE();
        if (count == 0)
        {
            count = 1; // a zero amount renders as 1
        }
        const uint16_t x = ReadUInt16BE();
        const uint16_t y = ReadUInt16BE();
        if (g_Config.ProtocolClientVersion >= CV_6017)
        {
            Move(1); // Grid Location?
        }

        const uint32_t containerSerial = ReadUInt32BE();
        const uint16_t color = ReadUInt16BE();
        if (i == 0)
        {
            CGameObject *container = g_World->FindWorldObject(containerSerial);
            if (container != nullptr)
            {
                TRACE(Network, "clearing container serial:%08x", containerSerial);
                if (container->IsCorpse())
                {
                    TRACE(Network, "container is a corpse");
                    container->ClearUnequipped();
                }
                else
                {
                    TRACE(Network, "contaienr cleared");
                    container->Clear();
                }

                /*if ((*(int(__thiscall **)(CGameContainer *))((int(__thiscall **)(_DWORD))containerObj1->GameObject.VTable
					+ 12))(containerObj1))
				{
					if (containerObj1->GameObject.Parent)
					{
						if ((*((int(**)(void))containerObj1->GameObject.Parent->VTable + 9))())
						{
							v3 = containerObj1->GameObject.Parent;
							if (v3->field_B8)
							{
								if ((*(int(**)(void))(*(_DWORD *)v3->field_B8 + 380))())
								{
									v4 = containerObj1->GameObject.Parent->field_B8;
									if (v4)
										(**(void(__stdcall ***)(_DWORD))v4)(1);
								}
							}
						}
					}
					sub_5A6FE0(containerObj1);
				}*/
            }
        }

        TRACE(
            Network,
            "- update container:%08x item:%08x graphic:%04x %04x count:%d x:%d y:%d color:%04x",
            containerSerial,
            serial,
            graphic,
            graphicIncrement,
            count,
            x,
            y,
            color);
        g_World->UpdateContainedItem(
            serial, graphic, graphicIncrement, count, x, y, containerSerial, color);
    }
}

PACKET_HANDLER(DenyMoveItem)
{
    if (g_World == nullptr)
    {
        return;
    }

    if (g_ObjectInHand.Enabled ||
        (g_ObjectInHand.Dropped && g_World->FindWorldItem(g_ObjectInHand.Serial) == nullptr))
    {
        if (g_World->ObjectToRemove == g_ObjectInHand.Serial)
        {
            g_World->ObjectToRemove = 0;
        }

        if (!g_ObjectInHand.UpdatedInWorld)
        {
            if ((g_ObjectInHand.Layer == 0u) && (g_ObjectInHand.Container != 0u) &&
                g_ObjectInHand.Container != 0xFFFFFFFF)
            {
                g_World->UpdateContainedItem(
                    g_ObjectInHand.Serial,
                    g_ObjectInHand.Graphic,
                    0,
                    g_ObjectInHand.TotalCount,
                    g_ObjectInHand.X,
                    g_ObjectInHand.Y,
                    g_ObjectInHand.Container,
                    g_ObjectInHand.Color);

                g_GumpManager.UpdateContent(g_ObjectInHand.Container, 0, GT_CONTAINER);
            }
            else
            {
                CGameItem *obj = g_World->GetWorldItem(g_ObjectInHand.Serial);

                if (obj != nullptr)
                {
                    obj->Graphic = g_ObjectInHand.Graphic;
                    obj->Color = g_ObjectInHand.Color;
                    obj->Count = g_ObjectInHand.TotalCount;
                    obj->SetFlags(g_ObjectInHand.Flags);
                    obj->SetX(g_ObjectInHand.X);
                    obj->SetY(g_ObjectInHand.Y);
                    obj->SetZ(g_ObjectInHand.Z);
                    obj->OnGraphicChange();

                    CGameObject *container = g_World->FindWorldObject(g_ObjectInHand.Container);

                    if (container != nullptr)
                    {
                        if (container->NPC)
                        {
                            g_World->PutEquipment(obj, container, g_ObjectInHand.Layer);

                            g_GumpManager.UpdateContent(obj->Container, 0, GT_PAPERDOLL);
                        }
                        else
                        {
                            g_World->RemoveObject(obj);
                            obj = nullptr;
                        }
                    }
                    else
                    {
                        g_World->RemoveFromContainer(obj);
                    }

                    if (obj != nullptr)
                    {
                        g_World->MoveToTop(obj);
                    }
                }
            }
        }

        g_GumpManager.CloseGump(g_ObjectInHand.Serial, 0, GT_DRAG);

        g_ObjectInHand.Clear();
    }

    uint8_t denyReason = ReadUInt8();

    if (denyReason < 5)
    {
        const astr_t errorMessages[] = {
            "You can not pick that up.",
            "That is too far away.",
            "That is out of sight.",
            "That item does not belong to you.  You'll have to steal it.",
            "You are already holding an item."
        };

        g_Game.CreateTextMessage(TT_SYSTEM, 0xFFFFFFFF, 3, 0, errorMessages[denyReason]);
    }
}

PACKET_HANDLER(EndDraggingItem)
{
    if (g_World == nullptr)
    {
        return;
    }

    //Unused
    //Move(2);
    //Move(2);

    g_ObjectInHand.Enabled = false;
    g_ObjectInHand.Dropped = false;
}

PACKET_HANDLER(DropItemAccepted)
{
    if (g_World == nullptr)
    {
        return;
    }

    g_ObjectInHand.Enabled = false;
    g_ObjectInHand.Dropped = false;
}

// The apply-core of the delete-object handler (0x1D): the removal is
// immediate here (party members and corpses are kept on purpose), there is
// no deferred-removal stage.
void CPacketManager::DeleteObject(uint32_t serial)
{
    if (serial == g_PlayerSerial)
    {
        return;
    }

    CGameObject *obj = g_World->FindWorldObject(serial);
    if (obj != nullptr)
    {
#if defined(XUO_ASSISTANT)
        // the client handler owns the removal (party members and corpses stay
        // on purpose); the assistant keeps only its bookkeeping, read here
        // before the object goes away
        CGameObject *assistTop = obj->GetTopObject();

        if (assistTop != nullptr && assistTop->IsPlayer())
        {
            xuoassist::g_AssistantEvents->OnTitleRedraw(serial);
        }
        else if (xuoassist::EnabledCommandRemovedPtrPosition())
        {
            if (serial == g_LastTargetObject)
            {
                xuoassist::g_LastTargetPosition = xuoassist::CPoint2Di(obj->GetX(), obj->GetY());
            }
            else if (serial == g_LastAttackObject)
            {
                xuoassist::g_LastAttackPosition = xuoassist::CPoint2Di(obj->GetX(), obj->GetY());
            }
        }

        if (g_Party.Contains((int)serial))
        {
            g_Party.SetMemberInfo(serial, obj->GetX(), obj->GetY(), obj->MapIndex, obj->GetName());
            xuoassist::g_AssistantEvents->OnMapUpdate(serial);
        }
#endif
        bool updateAbilities = false;
        const uint32_t cont = obj->Container & 0x7FFFFFFF;
        if (obj->Container != 0xFFFFFFFF)
        {
            CGameObject *top = obj->GetTopObject();
            if (top != nullptr)
            {
                if (top->IsPlayer())
                {
                    CGameItem *item = (CGameItem *)obj;
                    updateAbilities = (item->Layer == OL_1_HAND || item->Layer == OL_2_HAND);
                }

                CGameObject *tradeBox = top->FindSecureTradeBox();
                if (tradeBox != nullptr)
                {
                    g_GumpManager.UpdateContent(0, tradeBox->Serial, GT_TRADE);
                }
            }

            if (cont == g_PlayerSerial && ((CGameItem *)obj)->Layer == OL_NONE)
            {
                g_ObjectInHand.Enabled = false;
            }

            if (!obj->NPC && ((CGameItem *)obj)->Layer != OL_NONE)
            {
                g_GumpManager.UpdateContent(cont, 0, GT_PAPERDOLL);
            }

            g_GumpManager.UpdateContent(0, 0, GT_RESOURCETRACKER);
            g_GumpManager.UpdateContent(cont, 0, GT_CONTAINER);
            if (obj->Graphic == 0x0EB0)
            {
                g_GumpManager.CloseGump(serial, cont, GT_BULLETIN_BOARD_ITEM);
                CGumpBulletinBoard *bbGump =
                    (CGumpBulletinBoard *)g_GumpManager.UpdateGump(cont, 0, GT_BULLETIN_BOARD);

                if (bbGump != nullptr && bbGump->m_HTMLGump != nullptr)
                {
                    for (CBaseGUI *go = (CBaseGUI *)bbGump->m_HTMLGump->m_Items; go != nullptr;
                         go = (CBaseGUI *)go->m_Next)
                    {
                        if (go->Serial == serial)
                        {
                            bbGump->m_HTMLGump->Delete(go);
                            int posY = 0;
                            for (CBaseGUI *go1 = (CBaseGUI *)bbGump->m_HTMLGump->m_Items;
                                 go1 != nullptr;
                                 go1 = (CBaseGUI *)go1->m_Next)
                            {
                                if (go1->Type == GOT_BB_OBJECT)
                                {
                                    go1->SetY(posY);
                                    posY += 18;
                                }
                            }
                            bbGump->m_HTMLGump->CalculateDataSize();
                            break;
                        }
                    }
                }
            }
        }

        if (!g_CorpseManager.InList(0, serial))
        {
            if (obj->NPC)
            {
                if (g_Party.Contains(obj->Serial))
                {
                    g_GumpManager.UpdateContent(obj->Serial, 0, GT_STATUSBAR);
                    obj->RemoveRender();
                }
                else
                {
                    g_World->RemoveObject(obj);
                }
            }
            else
            {
                g_World->RemoveObject(obj);
                if (updateAbilities)
                {
                    g_Player->UpdateAbilities();
                }
            }
        }
    }
}

PACKET_HANDLER(DeleteObject)
{
    if (g_World == nullptr)
    {
        return;
    }

    DeleteObject(ReadUInt32BE());
}

PACKET_HANDLER(UpdateCharacter)
{
    if (g_World == nullptr)
    {
        return;
    }

    uint32_t serial = ReadUInt32BE();
    CGameCharacter *obj = g_World->FindWorldCharacter(serial);

    if (obj == nullptr)
    {
        return;
    }

#if defined(XUO_ASSISTANT)
    // the client handler applies the update; the assistant asks the server
    // for the status of characters it knows nothing about
    if (!obj->IsPlayer() && obj->MaxHits == 0)
    {
        xuoassist::g_Assistant.GetStatus(serial);
    }
#endif

    uint16_t graphic = ReadUInt16BE();
    uint16_t x = ReadUInt16BE();
    uint16_t y = ReadUInt16BE();
    char z = ReadUInt8();
    uint8_t direction = ReadUInt8();
    uint16_t color = ReadUInt16BE();
    uint8_t flags = ReadUInt8();
    uint8_t notoriety = ReadUInt8();

    // Bug #78
    // Outlands server somewhat sends back what seems to be invalid direction data
    // Looking at RunUO source, mobile directions flag is valid to be at most 0x87
    // https://github.com/runuo/runuo/blob/d715573172fc432a673825b0136444bdab7863b5/Server/Mobile.cs#L390-L405
    // But in Outlands when a Mobile has low HP and start running away, if the player
    // forces it to change direction by circling it, eventually a bad packet with a
    // direction of 0x08 will come in.
    if ((direction & 0x87) != direction)
    {
        // FIXME
        Warning(Network, "fix running direction: %d", direction);
        direction &= 0x87;
        direction |= 0x80; // wrong run bit in step/walk code
    }

    obj->Notoriety = notoriety;

    if (obj->IsPlayer())
    {
        obj->SetFlags(flags);
    }
    else
    {
        if (!obj->m_Steps.empty() && obj->Direction == obj->m_Steps.back().Direction)
        {
            CWalkData &wd = obj->m_Steps.back();

            obj->SetX(wd.X);
            obj->SetY(wd.Y);
            obj->SetZ(wd.Z);
            obj->Direction = wd.Direction;

            obj->m_Steps.clear();
        }

        g_World->UpdateGameObject(
            serial, graphic, 0, 0, x, y, z, direction, color, flags, 0, UGOT_ITEM, 1);
    }

    g_World->MoveToTop(obj);
}

PACKET_HANDLER(Warmode)
{
    if (g_World == nullptr)
    {
        return;
    }

    g_Player->Warmode = (ReadUInt8() != 0u);

    g_GumpManager.UpdateContent(g_PlayerSerial, 0, GT_STATUSBAR);

    CGumpPaperdoll *gump = (CGumpPaperdoll *)g_GumpManager.GetGump(g_PlayerSerial, 0, GT_PAPERDOLL);

    if (gump != nullptr && gump->m_ButtonWarmode != nullptr)
    {
        uint16_t graphic = 0x07E5;

        if (g_Player->Warmode)
        {
            graphic += 3;
        }

        gump->m_ButtonWarmode->Graphic = graphic;
        gump->m_ButtonWarmode->GraphicSelected = graphic + 2;
        gump->m_ButtonWarmode->GraphicPressed = graphic + 1;

        gump->WantRedraw = true;
    }

    g_World->MoveToTop(g_Player);
}

PACKET_HANDLER(PauseControl)
{
    /*g_ClientPaused = ReadUInt8();

	if (!g_ClientPaused)
	UO->ResumeClient();*/
}

PACKET_HANDLER(OpenPaperdoll)
{
    if (g_World == nullptr)
    {
        return;
    }

    uint32_t serial = ReadUInt32BE();

    CGameCharacter *obj = g_World->FindWorldCharacter(serial);

    auto text = ReadString(60);

    uint8_t flags = ReadUInt8();

    if (obj != nullptr)
    {
        obj->Title = text;
    }

    CGumpPaperdoll *gump = (CGumpPaperdoll *)g_GumpManager.UpdateGump(serial, 0, GT_PAPERDOLL);

    if (gump == nullptr)
    {
        gump = new CGumpPaperdoll(serial, 0, 0, false);
        g_GumpManager.AddGump(gump);
    }

    gump->CanLift = ((flags & 0x02) != 0);
    gump->UpdateDescription(text);
}

PACKET_HANDLER(ClientVersion)
{
    CPacketClientVersion(g_Config.ClientVersionString)
        .Send(); // Send client data version instead protocol version
}

PACKET_HANDLER(Ping)
{
    g_Ping = 0;
}

// The apply-core of the weather handler (0x65), verbatim from the client
// mutation down. The assistant weather mirror and the weather filter stay in
// the wire handler.
void CPacketManager::SetWeather(uint8_t type, uint8_t count, uint8_t temperature)
{
    g_Weather.Reset();

    g_Weather.Type = type;
    g_Weather.Count = count;

    bool showMessage = (g_Weather.Count > 0);

    if (g_Weather.Count > 70)
    {
        g_Weather.Count = 70;
    }

    g_Weather.Temperature = temperature;
    g_Weather.Timer = g_Ticks + WEATHER_TIMER;
    g_Weather.Generate();

    switch (type)
    {
        case 0:
        {
            if (showMessage)
            {
                g_Game.CreateTextMessage(TT_SYSTEM, 0xFFFFFFFF, 3, 0, "It begins to rain.");
            }

            break;
        }
        case 1:
        {
            if (showMessage)
            {
                g_Game.CreateTextMessage(TT_SYSTEM, 0xFFFFFFFF, 3, 0, "A fierce storm approaches.");
            }

            break;
        }
        case 2:
        {
            if (showMessage)
            {
                g_Game.CreateTextMessage(TT_SYSTEM, 0xFFFFFFFF, 3, 0, "It begins to snow.");
            }

            break;
        }
        case 3:
        {
            if (showMessage)
            {
                g_Game.CreateTextMessage(TT_SYSTEM, 0xFFFFFFFF, 3, 0, "A storm is brewing.");
            }

            break;
        }
        case 4:
        {
            g_Weather.Earthquake(3, 1);
            g_Game.CreateTextMessage(TT_SYSTEM, 0xFFFFFFFF, 3, 0, "An earthquake is in action");
        }
        // fall through
        case 0xFE:
        case 0xFF:
        {
            g_Weather.Timer = 0;
            break;
        }
        default:
            break;
    }
}

PACKET_HANDLER(SetWeather)
{
    const uint8_t type = ReadUInt8();
    const uint8_t count = ReadUInt8();
    const uint8_t temperature = ReadUInt8();

#if defined(XUO_ASSISTANT)
    // the assistant keeps the weather report mirrored for its weather controls;
    xuoassist::g_Weather.Type = type;
    xuoassist::g_Weather.Count = count;
    xuoassist::g_Weather.Temperature = temperature;
    if (xuoassist::g_AssistantConfig.WeatherFilter())
    {
        return;
    }
#endif

    // Pre-2.0.0 servers signal a season change through this packet: the 1998
    // handler (0x45c970 → 0x47d610) stores season=count and temperature=temp
    // on its weather object and skips the normal weather setup (the season
    // callback 0x478cd0 there is a stub — no music, no journal). crossuo
    // applies the season through the 0xBC path; the music slot stays silent
    // like the 1998 client.
    if (g_Config.ProtocolClientVersion < CV_200 && type == 0xFE)
    {
        SetSeason(count, 0);
        return;
    }

    // The server re-sends this packet while an episode runs (the density ramps
    // 0..70..0 with the type held constant). Re-applying every copy restarts
    // the particle effects and repeats the "It begins to ..." notice, so apply
    // only when the type changes or the previous weather already expired.
    // g_Weather.Timer is the activity marker: SetWeather arms it for WEATHER_TIMER
    // the stop types and expiry clear it.
    if (g_Weather.Type == type && g_Weather.Timer >= g_Ticks)
    {
        return;
    }

    SetWeather(type, count, temperature);
}

PACKET_HANDLER(PersonalLightLevel)
{
    uint32_t serial = ReadUInt32BE();
    uint8_t level = ReadUInt8();

    if (level > 0x1F)
    {
        level = 0x1F;
    }

#if defined(XUO_ASSISTANT)
    // the assistant tracks the player's light for its light controls;
    // while "always light" is on, server updates leave the held light
    // untouched (the assistant's own light packets bypass this gate)
    xuoassist::g_PersonalLightLevel = level;
    // the veto scope is deliberately packet-wide: it applies to every 0x4E
    if (xuoassist::g_AssistantConfig.LightFilter())
    {
        return;
    }
#endif

    if (serial == g_PlayerSerial)
    {
        g_PersonalLightLevel = level;
    }
}

// The apply-core of the ambient-light handler (0x4F). The assistant light
// mirror and the light filter stay in the wire handler.
void CPacketManager::SetLightLevel(uint8_t level)
{
    if (level > 0x1F)
    {
        level = 0x1F;
    }

    g_LightLevel = level;
}

PACKET_HANDLER(LightLevel)
{
    uint8_t level = ReadUInt8();

    if (level > 0x1F)
    {
        level = 0x1F;
    }

#if defined(XUO_ASSISTANT)
    // the assistant tracks the ambient light for its light controls; while
    // "always light" is on, server updates leave the held light untouched
    // (the assistant's own light calls bypass this gate)
    xuoassist::g_LightLevel = level;
    if (xuoassist::g_AssistantConfig.LightFilter())
    {
        return;
    }
#endif

    SetLightLevel(level);
}

PACKET_HANDLER(EnableLockedFeatures)
{
    if (g_Config.ProtocolClientVersion >= CV_60142)
    {
        g_LockedClientFeatures = ReadUInt32BE();
    }
    else
    {
        g_LockedClientFeatures = ReadUInt16BE();
    }

    g_ChatEnabled = bool(g_LockedClientFeatures & LFF_T2A);
    g_ChatManager.ChatStatus = g_ChatEnabled ? CS_ENABLED : CS_DISABLED;
    uo_update_animation_tables(g_LockedClientFeatures);
}

// Reads a null-terminated big-endian unicode string, bounded by the remaining
// frame bytes (chat frames may arrive truncated from legacy servers)
static wstr_t ReadChatUnicodeString(CPacketManager *pm)
{
    wstr_t result;
    while (pm->Size - pm->Pos() >= 2)
    {
        uint16_t c = pm->ReadUInt16BE();
        if (c == 0)
        {
            break;
        }
        result.push_back(wchar_t(c));
    }
    return result;
}

static astr_t ChatFormatMessage(astr_t text, const astr_t &arg1, const astr_t &arg2)
{
    if (!arg1.empty())
    {
        size_t pos = text.find("%1");
        if (pos != astr_t::npos)
        {
            text.replace(pos, 2, arg1);
        }
    }

    if (!arg2.empty())
    {
        size_t pos = text.find("%2");
        if (pos != astr_t::npos)
        {
            text.replace(pos, 2, arg2);
        }
    }
    return text;
}

// Conference speech cleanup + journal delivery. The speaker arrives as
// <color digit><serial in brackets><name> (e.g. "0<120>test") and the text as
// "{Channel} text"; log the parsed values so journal output can be checked
// against the server-side chat log.
static void DisplayConferenceSpeech(const astr_t &username, astr_t text)
{
    astr_t speaker = username;
    if (!speaker.empty() && isdigit(speaker[0]) != 0)
    {
        speaker.erase(0, 1);
    }
    const size_t bracketStart = speaker.find('<');
    const size_t bracketEnd = speaker.find('>');
    if (bracketStart == 0 && bracketEnd != astr_t::npos)
    {
        speaker.erase(0, bracketEnd + 1);
    }

    const size_t start = text.find('{');
    if (start != astr_t::npos)
    {
        const size_t end = text.find('}', start);
        if (end != astr_t::npos)
        {
            text.erase(start, end - start + 1);
        }
    }
    while (!text.empty() && text.front() == ' ')
    {
        text.erase(0, 1);
    }

    Info(Network, "CHATTEST: speech speaker='%s' text='%s'", speaker.c_str(), text.c_str());

    if (!text.empty())
    {
        char buf[256];
        snprintf(buf, sizeof(buf), "%s: %s", speaker.c_str(), text.c_str());
        g_Game.CreateTextMessage(TT_SYSTEM, 0, 3, 0x0256, buf);
    }
}

PACKET_HANDLER(ChatMessage)
{
    if (getenv("XUO_CHAT_TEST") != nullptr)
    {
        Info(Network, "CHATTEST: recv 0xB2 size=%d remaining=%d", (int)Size, (int)(Size - Pos()));
        INFO_DUMP(Network, "CHATTEST 0xB2:", Start, (int)Size);
    }
    if (Size - Pos() < 2)
    {
        return;
    }

    // The 4-byte language block sits between the command word and the first
    // string only; follow-up strings in the same command start immediately
    auto readString = [&](bool skipLanguage) -> wstr_t
    {
        const size_t minimum = skipLanguage ? 6 : 2; // skipped block / null terminator
        if (Size - Pos() < minimum)
        {
            Move(intptr_t(Size - Pos()));
            return {};
        }
        if (skipLanguage)
        {
            Move(4);
        }
        return ReadChatUnicodeString(this);
    };

    const uint16_t command = ReadUInt16BE();

    switch (command)
    {
        case CHATSRV_ADD_CHANNEL: // conference created
        {
            const astr_t name = str_from(readString(true));
            const bool hasPassword = (Size - Pos() >= 2) && ReadUInt16BE() == 0x31;
            g_ChatManager.CurrentChannelName = name;
            g_ChatManager.AddChannel(name, hasPassword);
            g_GumpManager.UpdateContent(0, 0, GT_CHAT);
            break;
        }
        case CHATSRV_REMOVE_CHANNEL: // conference destroyed
        {
            g_ChatManager.RemoveChannel(str_from(readString(true)));
            g_GumpManager.UpdateContent(0, 0, GT_CHAT);
            break;
        }
        case CHATSRV_REQUEST_NAME: // chat enabled, username request pending
        {
            g_ChatManager.ChatStatus = CS_ENABLED_USER_REQUEST;
            break;
        }
        case CHATSRV_CLOSE_CHAT: // chat closed
        {
            g_ChatManager.Clear();
            g_ChatManager.CurrentChannelName = {};
            g_ChatManager.ChatStatus = CS_DISABLED;
            g_GumpManager.CloseGump(0, 0, GT_CHAT);
            break;
        }
        case CHATSRV_NAME_ACCEPTED: // chat username accepted
        {
            readString(true); // accepted username (unused)
            g_ChatManager.ChatStatus = CS_ENABLED;
            CPacketChatJoin(L"General").Send();
            break;
        }
        case CHATSRV_ADD_USER: // user entered the chat
        {
            Move(4);
            if (Size - Pos() >= 2)
            {
                ReadUInt16BE(); // user type (ignored, no user list UI)
            }
            readString(true); // username (ignored)
            break;
        }
        case CHATSRV_REMOVE_USER: // user left the chat
        {
            readString(true); // username (ignored)
            break;
        }
        case CHATSRV_CLEAR_USERS: // clear all players
        {
            break;
        }
        case CHATSRV_JOINED_CHANNEL: // joined a conference
        {
            const astr_t name = str_from(readString(true));
            g_ChatManager.CurrentChannelName = name;
            g_GumpManager.UpdateContent(0, 0, GT_CHAT);
            char buf[256];
            snprintf(buf, sizeof(buf), "You have joined the %s channel.", name.c_str());
            g_Game.CreateTextMessage(TT_SYSTEM, 0, 3, 0x0256, buf);
            break;
        }
        case CHATSRV_LEFT_CHANNEL: // left a conference
        {
            const astr_t name = str_from(readString(true));
            // we are no longer in any channel: drop the stale label so the
            // conference gump stops showing it after a reopen
            g_ChatManager.CurrentChannelName = {};
            g_GumpManager.UpdateContent(0, 0, GT_CHAT);
            char buf[256];
            snprintf(buf, sizeof(buf), "You have left the %s channel.", name.c_str());
            g_Game.CreateTextMessage(TT_SYSTEM, 0, 3, 0x0256, buf);
            break;
        }
        case CHATSRV_CHANNEL_MESSAGE_ECHO: // sent to every conference member, including the sender
        {
            // wire: cmd, language(4), then two null-terminated strings:
            // the speaker and "{Channel} text" (readString skips the
            // language block itself)
            const astr_t username = str_from(readString(true));
            const astr_t text = str_from(readString(false));
            DisplayConferenceSpeech(username, text);
            break;
        }
        case CHATSRV_CHANNEL_MESSAGE:
        case CHATSRV_CHANNEL_EMOTE:
        case CHATSRV_CHANNEL_PRIVATE:
        {
            const astr_t username = str_from(readString(true));
            const astr_t text = str_from(readString(false));
            DisplayConferenceSpeech(username, text);
            break;
        }
        default:
        {
            if ((command >= 0x0001 && command <= 0x0024) ||
                (command >= 0x0028 && command <= 0x002C))
            {
                const astr_t &msg = g_ChatManager.GetConferenceMessage(command - 1);
                if (!msg.empty())
                {
                    const astr_t text = str_from(readString(true));
                    const bool hasSecond = (command - 1 == 0x000A || command - 1 == 0x0017);
                    g_Game.CreateTextMessage(
                        TT_SYSTEM,
                        0,
                        3,
                        0x0256,
                        ChatFormatMessage(msg, text, hasSecond ? text : astr_t()));
                }
            }
            break;
        }
    }
}

PACKET_HANDLER(OpenContainer)
{
    if (g_World == nullptr)
    {
        return;
    }

    uint32_t serial = ReadUInt32BE();
    uint16_t gumpid = ReadUInt16BE();

#if defined(XUO_ASSISTANT)
    if (gumpid != 0x0030)
    {
        // the assistant tracks the last opened (non-shop) container
        xuoassist::g_LastContainerObject = serial;
    }
#endif

    CGump *gump = nullptr;
    if (gumpid == 0xFFFF) //Spellbook
    {
        int gameWindowCenterX =
            (g_ConfigManager.GameWindowX - 4) + g_ConfigManager.GameWindowWidth / 2;
        int gameWindowCenterY =
            (g_ConfigManager.GameWindowY - 4) + g_ConfigManager.GameWindowHeight / 2;

        int x = gameWindowCenterX - 200;
        int y = gameWindowCenterY - 100;

        if (x < 0)
        {
            x = 0;
        }

        if (y < 0)
        {
            y = 0;
        }

        gump = new CGumpSpellbook(serial, x, y);
        g_Game.PlaySoundEffect(0x0055);
    }
    else if (gumpid == 0x0030) //Buylist
    {
#if defined(XUO_ASSISTANT)
        // the shop agent snapshots the vendor stock and can consume the open
        // (an auto-buy replays the list itself); the client then keeps its
        // shop gump closed
        if (!xuoassist::g_ShopAgent.OnOpenContainer(serial))
        {
            return;
        }
#endif
        g_GumpManager.CloseGump(serial, 0, GT_SHOP);

        CGameCharacter *vendor = g_World->FindWorldCharacter(serial);

        if (vendor != nullptr)
        {
            CGumpShop *buyGump = new CGumpShop(serial, true, 150, 5);
            gump = buyGump;
            buyGump->Visible = true;

            for (int layer = OL_BUY_RESTOCK; layer < OL_BUY + 1; layer++)
            {
                CGameItem *item = vendor->FindLayer((int)layer);

                if (item == nullptr)
                {
                    Info(Network, "buy layer %i not found", layer);
                    continue;
                }

                item = (CGameItem *)item->m_Items;

                if (item == nullptr)
                {
                    Info(Network, "buy items not found");
                    continue;
                }

                bool reverse = (item->GetX() > 1);

                if (reverse)
                {
                    while (item != nullptr && item->m_Next != nullptr)
                    {
                        item = (CGameItem *)item->m_Next;
                    }
                }

                CGUIHTMLGump *htmlGump = buyGump->m_ItemList[0];

                int currentY = 0;

                for (CBaseGUI *shopItem = (CBaseGUI *)htmlGump->m_Items; shopItem != nullptr;
                     shopItem = (CBaseGUI *)shopItem->m_Next)
                {
                    if (shopItem->Type == GOT_SHOPITEM)
                    {
                        currentY += shopItem->GetSize().Height;
                    }
                }

                while (item != nullptr)
                {
                    CGUIShopItem *shopItem = (CGUIShopItem *)htmlGump->Add(new CGUIShopItem(
                        item->Serial,
                        item->Graphic,
                        item->Color,
                        item->Count,
                        item->Price,
                        item->GetName(),
                        0,
                        currentY));
                    shopItem->NameFromCliloc = item->NameFromCliloc;

                    if (currentY == 0)
                    {
                        shopItem->Selected = true;
                        shopItem->CreateNameText();
                        shopItem->UpdateOffsets();
                    }

                    currentY += shopItem->GetSize().Height;

                    if (reverse)
                    {
                        item = (CGameItem *)item->m_Prev;
                    }
                    else
                    {
                        item = (CGameItem *)item->m_Next;
                    }
                }

                htmlGump->CalculateDataSize();
            }
        }
        else
        {
            Info(Network, "buy vendor not found");
        }
    }
    else //Container
    {
        uint16_t graphic = 0xFFFF;

        // The large container art only ships with the 7.0.6.0+ data
        if (g_ConfigManager.LargeGumps && g_Config.ProtocolClientVersion >= VERSION(7, 0, 60, 0))
        {
            switch (gumpid)
            {
                case 0x3E:
                    gumpid = 0X06E9;
                    break;
                case 0x44:
                    gumpid = 0x9CE3;
                    break;
                case 0x48:
                    gumpid = 0x06E8;
                    break;
                case 0x49:
                    gumpid = 0x9CDF;
                    break;
                case 0x4A:
                    gumpid = 0x9CDD;
                    break;
                case 0x4D:
                    gumpid = 0x06EA;
                    break;
                case 0x4E:
                    gumpid = 0x06E6;
                    break;
                case 0x4F:
                    gumpid = 0x06E5;
                    break;
                case 0x51:
                    gumpid = 0x06E7;
                    break;
                default:
                    break;
            }
        }

        for (int i = 0; i < (int)g_Container.size(); i++)
        {
            if (gumpid == g_Container[i].Gump)
            {
                graphic = (uint16_t)i;
                break;
            }
        }

        if (graphic == 0xFFFF)
        {
            return;
        }

        const auto pos = ContainerNextPosition(gumpid);
        gump = new CGumpContainer(serial, gumpid, pos.X, pos.Y);
        gump->Graphic = graphic;
        g_Game.ExecuteGump(gumpid);
    }

    if (gump == nullptr)
    {
        return;
    }

    gump->ID = gumpid;

    if (gumpid != 0x0030)
    {
        if (static_cast<unsigned int>(!g_ContainerStack.empty()) != 0u)
        {
            for (auto cont = g_ContainerStack.begin(); cont != g_ContainerStack.end(); ++cont)
            {
                if (cont->Serial == serial)
                {
                    gump->SetX(cont->X);
                    gump->SetY(cont->Y);
                    gump->Minimized = cont->Minimized;
                    gump->MinimizedX = cont->MinimizedX;
                    gump->MinimizedY = cont->MinimizedY;
                    gump->LockMoving = cont->LockMoving;

                    if (gumpid != 0xFFFF)
                    {
                        if (cont->Minimized)
                        {
                            gump->Page = 1;
                        }
                        else
                        {
                            gump->Page = 2;
                        }
                    }

                    g_ContainerStack.erase(cont);

                    break;
                }
            }

            if (g_CheckContainerStackTimer < g_Ticks)
            {
                g_ContainerStack.clear();
            }
        }

        CGameItem *obj = g_World->FindWorldItem(serial);

        if (obj != nullptr)
        {
            /*if (gumpid != 0xFFFF)*/ obj->Opened = true;
            if (!obj->IsCorpse() && gumpid != 0xFFFF)
            {
                g_World->ClearContainer(obj);
            }

            if (gumpid == 0xFFFF)
            {
                ((CGumpSpellbook *)gump)->UpdateGraphic(obj->Graphic);
            }
        }
    }

    g_GumpManager.AddGump(gump);
}

PACKET_HANDLER(UpdateSkills)
{
    if (g_World == nullptr)
    {
        return;
    }

    uint8_t type = ReadUInt8();
    bool haveCap = (((type != 0u) && type <= 0x03) || type == 0xDF);
    bool isSingleUpdate = (type == 0xFF || type == 0xDF);
    TRACE(Network, "skill update type %i (cap=%d)", type, haveCap);

    if (type == 0xFE)
    {
        int count = ReadInt16BE();
        g_SkillsManager.Clear();

        for (int i = 0; i < count; i++)
        {
            bool haveButton = (ReadUInt8() != 0);
            int nameLength = ReadUInt8();
            g_SkillsManager.Add(CSkill(haveButton, ReadString(nameLength)));
        }

        g_SkillsManager.Sort();

        return;
    }

    CGumpSkills *gump = (CGumpSkills *)g_GumpManager.UpdateGump(0, 0, GT_SKILLS);

    if (!isSingleUpdate && (type == 1 || type == 3 || g_SkillsManager.SkillsRequested))
    {
        g_SkillsManager.SkillsRequested = false;

        if (gump == nullptr)
        {
            gump = new CGumpSkills(0, 0, false, 250);
            g_GumpManager.AddGump(gump);
        }

        gump->Visible = true;
    }

    while (!IsEOF())
    {
        uint16_t id = ReadUInt16BE();

        if (IsEOF())
        {
            break;
        }

        if ((id == 0u) && (type == 0u))
        {
            break;
        }

        // Pre-2.0.0 wire: entries are {id u16, value u16}; the id is 1-based
        // (decremented) only in the sub-0x01 list, and the single-update
        // (0xFF) frame carries a single {index, value} pair. 2.0+ entries are
        // {id, base, real, lock[, cap]} with 0-based ids in subs 0x00/0x02.
        const bool legacySkillEntry = (g_Config.ProtocolClientVersion < CV_200);

        if (legacySkillEntry)
        {
            if (type == 0x01)
            {
                id--;
            }
        }
        else if ((type == 0u) || type == 0x02)
        {
            id--;
        }

        uint16_t baseVal;
        uint16_t realVal;
        uint8_t lock = 0;
        uint16_t cap = 1000;

        if (legacySkillEntry)
        {
            baseVal = realVal = ReadUInt16BE();
        }
        else
        {
            baseVal = ReadUInt16BE();
            realVal = ReadUInt16BE();
            lock = ReadUInt8();

            if (haveCap)
            {
                cap = ReadUInt16BE();
            }
        }

        CSkill *skill = g_SkillsManager.Get(id);

        if (id < g_SkillsManager.Count && skill != nullptr)
        {
            if (isSingleUpdate)
            {
                float change = (float)(baseVal / 10.0f) - skill->BaseValue;

                if (change != 0.0f)
                {
                    char str[128] = { 0 };
                    sprintf_s(
                        str,
                        "Your skill in %s has %s by %.1f%%.  It is now %.1f%%.",
                        skill->Name.c_str(),
                        ((change < 0) ? "decreased" : "increased"),
                        std::abs(change),
                        skill->BaseValue + change);
                    //else if (change > 0) sprintf(str, "Your skill in %s has increased by %.1f%%.  It is now %.1f%%.", UO->m_Skills[id].m_Name.c_str(), change, obj->GetSkillBaseValue(id) + change);
                    g_Game.CreateTextMessage(TT_SYSTEM, 0, 3, 0x58, str);
                }
            }

            skill->BaseValue = (float)(baseVal / 10.0f);
            skill->Value = (float)(realVal / 10.0f);
            skill->Cap = (float)(cap / 10.0f);
            skill->LockStatus = lock;

#if defined(XUO_ASSISTANT)
            // the assistant seeds its skill-delta baseline (the real value)
            // on the first update and feeds the skills-tab refresh
            if (skill->OldValue == 0.0f)
            {
                skill->OldValue = (float)(realVal / 10.0f);
            }

            xuoassist::g_AssistantEvents->OnSkillUpdated((int)id);
#endif

            if (gump != nullptr)
            {
                gump->UpdateSkillValue(id);
            }

            if (haveCap)
            {
                DEBUG(Network, "skill %i is %i|%i|%i", id, baseVal, realVal, cap);
            }
            else
            {
                DEBUG(Network, "skill %i is %i|%i", id, baseVal, realVal);
            }
        }
        else
        {
            DEBUG(Network, "unknown skill update %d", id);
        }

        if (isSingleUpdate)
        {
            break;
        }
    }

#if defined(XUO_ASSISTANT)
    // the assistant skills-tab refresh (fired once per 0x3A packet, after the
    // per-skill walk; the 0xFE skill-list build returns above this.
    xuoassist::g_AssistantEvents->OnSkillsRefreshed();
#endif

    g_SkillsManager.UpdateSkillsSum();

    if (gump != nullptr)
    {
        gump->UpdateSkillsSum();
    }

    TRACE(Network, "skill(s) updated");
}

PACKET_HANDLER(ExtendedCommand)
{
    uint16_t cmd = ReadUInt16BE();

    switch (cmd)
    {
        case 0:
            break;
        case 1: //Initialize Fast Walk Prevention
        {
            for (int i = 0; i < 6; i++)
            {
                g_Player->m_FastWalkStack.SetValue((int)i, ReadUInt32BE());
            }

            break;
        }
        case 2: //Add key to Fast Walk Stack
        {
            g_Player->m_FastWalkStack.AddValue(ReadUInt32BE());

            break;
        }
        case 3:
        {
            // TODO: new, identify version introduction
            break;
        }
        case 4: //Close generic gump
        {
            uint32_t id = ReadUInt32BE();
            uint32_t button = ReadUInt32BE();

            for (CGump *gump = (CGump *)g_GumpManager.m_Items; gump != nullptr;)
            {
                CGump *next = (CGump *)gump->m_Next;

                if (gump->GumpType == GT_GENERIC && gump->ID == id)
                {
                    ((CGumpGeneric *)gump)->SendGumpResponse(button);
                }

                gump = next;
            }

            break;
        }
        case 5: //Screen size
        {
            //g_GameWindowSizeX = unpack16(buf + 5);
            //g_GameWindowSizeY = unpack16(buf + 9);
            break;
        }
        case 6: //Party commands
        {
            g_Party.ParsePacketData(*this);

            break;
        }
        case 8: //Set cursor / map
        {
            g_Game.ChangeMap(ReadUInt8());

            break;
        }
        case 0xC: //Close statusbar gump
        {
            // Unused, identify drop version
            uint32_t serial = ReadUInt32BE();
            g_GumpManager.CloseGump(serial, 0, GT_STATUSBAR);

            break;
        }
        case 0x10: //DisplayEquipmentInfo
        {
            const uint32_t serial = ReadUInt32BE();
            CGameItem *item = g_World->FindWorldItem(serial);
            if (item == nullptr)
            {
                return;
            }

            struct SAttrEntry
            {
                uint32_t ClilocNum{ 0 };
                short Charges{ 0 };
            };

            const uint32_t clilocNum = ReadUInt32BE();
            astr_t crafterName;
            uint16_t crafterNameLen = 0;
            uint32_t next = ReadUInt32BE();
            if (next == 0xFFFFFFFD)
            {
                crafterNameLen = ReadUInt16BE();
                if (crafterNameLen != 0u)
                {
                    // bounds-checked read, truncated at the first NUL like the
                    // ReadString/c_str() text the two halves used before
                    crafterName = astr_t(ReadString(crafterNameLen).c_str());
                }
            }
            if (crafterNameLen != 0)
            {
                next = ReadUInt32BE();
            }

            // -4 because the last 4 bytes of the packet are 0xFFFFFFFF
            uint8_t *end = Start + Size - 4;
            std::vector<SAttrEntry> entries;
            entries.reserve(size_t(end - Ptr) / 6u + 1u); // 6 bytes minimum per entry
            uint8_t walkCount = 0;                        // mirror of the per-entry count evolution
            while (Ptr < end)
            {
                if (walkCount != 0 || next == 0xFFFFFFFD || next == 0xFFFFFFFC)
                {
                    next = ReadInt32BE();
                }
                SAttrEntry entry;
                entry.ClilocNum = next;
                entry.Charges = ReadInt16BE();
                entries.push_back(entry);
                if (entry.Charges != -1)
                {
                    walkCount += 20;
                }
                walkCount++;
            }

            item->JournalPrefix = "";
            wstr_t str;
#if defined(XUO_ASSISTANT)
            const uint16_t textColor = 0x3B2;
#endif
            if (clilocNum != 0)
            {
                str = g_ClilocManager.Cliloc(g_Language)->GetW(clilocNum, true);
                if (str.length() > 0)
                {
#if defined(XUO_ASSISTANT)
                    xuoassist::g_AssistantEvents->OnInspectorUpdate(serial);
#endif
                    item->SetName(str_from(str));
                }
#if defined(XUO_ASSISTANT)
                xuoassist::CJournalMessage message(serial, textColor, str_from(str));
                message.Flags = xuoassist::JMT_SYSTEM;
                xuoassist::g_AssistantEvents->OnJournalMessage(message);
#endif
                const uint8_t font = uint8_t(g_ConfigManager.ChatFont); // 0x03
                if (str.length() != 0)
                {
                    g_Game.CreateUnicodeTextMessage(TT_OBJECT, serial, font, 0x3B2, str);
                }
            }

            str = {};
            if (crafterNameLen != 0)
            {
                str = L"Crafted by " + wstr_from_utf8(crafterName);
            }
            if (next == 0xFFFFFFFC)
            {
                str += L"[Unidentified";
            }

            uint8_t count = 0;
            for (const SAttrEntry &entry : entries)
            {
                auto attrsString = g_ClilocManager.Cliloc(g_Language)->GetW(entry.ClilocNum, true);
                if (entry.Charges == -1)
                {
                    if (count > 0)
                    {
                        str += L"/";
                        str += attrsString;
                    }
                    else
                    {
                        str += L" [";
                        str += attrsString;
                    }
                }
                else
                {
                    str += L"\n[";
                    str += attrsString;
                    str += L" : ";
                    str += wstr_from(entry.Charges);
                    str += L"]";
                    count += 20;
                }
                count++;
            }
            if ((count < 20 && count > 0) || (next == 0xFFFFFFFC && count == 0))
            {
                str += L"]";
            }

            if (str.length() != 0u)
            {
#if defined(XUO_ASSISTANT)
                xuoassist::CJournalMessage message(serial, textColor, str_from(str));
                message.Flags = xuoassist::JMT_SYSTEM;
                xuoassist::g_AssistantEvents->OnJournalMessage(message);
#endif
                const uint8_t font = uint8_t(g_ConfigManager.ChatFont); // 0x03
                g_Game.CreateUnicodeTextMessage(TT_OBJECT, serial, font, 0x3B2, str);
            }
            CPacketMegaClilocRequestOld(serial).Send();
            break;
        }
        case 0x11:
        {
            // TODO: new, identify version introduction
            break;
        }
        case 0x14: //Display Popup/context menu (2D and KR)
        {
#if defined(XUO_ASSISTANT)
            // the context-menu wait flag for scripts/macros, then
            xuoassist::g_ContextMenuReceived = true;
            {
                uint8_t *savedPtr = Ptr;
                if (!xuoassist::g_ContextMenuManager.OnPacketReceived(*this))
                {
                    return;
                }
                Ptr = savedPtr;
            }
#endif
            CGumpPopupMenu::Parse(*this);

            break;
        }
        case 0x16: //Close User Interface Windows
        {
            //ID:
            //0x01: Paperdoll
            //0x02: Status
            //0x08: Character Profile
            //0x0C: Container
            uint32_t id = ReadUInt32BE();
            uint32_t serial = ReadUInt32BE();

            switch (id)
            {
                case 1: //Paperdoll
                {
                    g_GumpManager.CloseGump(serial, 0, GT_PAPERDOLL);
                    break;
                }
                case 2: //Statusbar
                {
                    g_GumpManager.CloseGump(serial, 0, GT_STATUSBAR);
                    break;
                }
                case 8: //Character Profile
                {
                    g_GumpManager.CloseGump(serial, 0, GT_PROFILE);
                    break;
                }
                case 0xC: //Container
                {
                    g_GumpManager.CloseGump(serial, 0, GT_CONTAINER);
                    break;
                }
                default:
                    break;
            }

            break;
        }
        case 0x17:
        {
            // TODO: new, identify version introduction
            break;
        }
        case 0x18: //Enable map (diff) patches
        {
            g_MapManager.ApplyPatches(*this);

            break;
        }
        case 0x19: //Extended stats
        {
            uint8_t version = ReadUInt8();
            uint32_t serial = ReadUInt32BE();

            switch (version)
            {
                case 0:
                {
                    CGameCharacter *bonded = g_World->FindWorldCharacter(serial);
                    if (bonded == nullptr)
                    {
                        break;
                    }

                    bool dead = ReadUInt8() != 0u;
                    bonded->SetDead(dead);
                    break;
                }
                case 2:
                {
                    if (serial == g_PlayerSerial)
                    {
                        const uint8_t _updateGump = ReadUInt8();
                        (void)_updateGump;
                        uint8_t state = ReadUInt8();
                        g_DrawStatLockers = true;

                        g_Player->LockStr = (state >> 4) & 3;
                        g_Player->LockDex = (state >> 2) & 3;
                        g_Player->LockInt = state & 3;

                        CGump *statusbar = g_GumpManager.GetGump(g_PlayerSerial, 0, GT_STATUSBAR);

                        if (statusbar != nullptr && !statusbar->Minimized)
                        {
                            statusbar->WantUpdateContent = true;
                        }
                    }
                    break;
                }
                case 5:
                {
                    if (g_World == nullptr)
                    {
                        return;
                    }

                    CGameCharacter *character = g_World->FindWorldCharacter(serial);
                    if (character == nullptr)
                    {
                        break;
                    }

                    // Two layout flavors share this version: a plain dead-flag
                    // update or an explicit animation request (marked by the
                    // 0xFF second byte). Peek at the marker first, then fall
                    // back to the original position to re-parse either form.
                    const size_t pos = Pos();
                    const uint8_t _zero = ReadUInt8();
                    (void)_zero;
                    const uint8_t type2 = ReadUInt8();
                    if (type2 == 0xFF)
                    {
                        if (Size - Pos() < 5)
                        {
                            break;
                        }

                        const uint8_t status = ReadUInt8();
                        const uint16_t animation = ReadUInt16BE();
                        const uint16_t frame = ReadUInt16BE();
                        if (status == 0 && animation == 0 && frame == 0)
                        {
                            // Not an animation after all, re-parse as v0
                            Seek(pos);
                            bool dead = ReadUInt8() != 0u;
                            character->SetDead(dead);
                            break;
                        }

                        character->SetAnimation(uint8_t(animation), 0, uint8_t(frame));
                    }
                    else if (serial == g_PlayerSerial)
                    {
                        Seek(pos);
                        const uint8_t _updateGump = ReadUInt8();
                        (void)_updateGump;
                        uint8_t state = ReadUInt8();
                        g_DrawStatLockers = true;

                        g_Player->LockStr = (state >> 4) & 3;
                        g_Player->LockDex = (state >> 2) & 3;
                        g_Player->LockInt = state & 3;

                        CGump *statusbar = g_GumpManager.GetGump(g_PlayerSerial, 0, GT_STATUSBAR);

                        if (statusbar != nullptr && !statusbar->Minimized)
                        {
                            statusbar->WantUpdateContent = true;
                        }
                    }
                    else
                    {
                        // Plain dead-flag flavor for a non-player character
                        Seek(pos);
                        bool dead = ReadUInt8() != 0u;
                        character->SetDead(dead);
                    }
                    break;
                }
                default:
                    break;
            }
            break;
        }
        case 0x1B: //New spellbook content
        {
            Move(2);
            uint32_t serial = ReadUInt32BE();

            CGameItem *spellbook = g_World->FindWorldItem(serial);

            if (spellbook == nullptr)
            {
                Info(Network, "spellbook not found");
                return;
            }

            g_World->ClearContainer(spellbook);

            const uint16_t _graphic = ReadUInt16BE();
            (void)_graphic;
            const auto _bookType = (SPELLBOOK_TYPE)ReadUInt16BE();
            (void)_bookType;

            for (int j = 0; j < 2; j++)
            {
                uint32_t spells = 0;

                for (int i = 0; i < 4; i++)
                {
                    spells |= (ReadUInt8() << (i * 8));
                }

                for (int i = 0; i < 32; i++)
                {
                    if ((spells & (1 << i)) != 0u)
                    {
                        CGameItem *spellItem = new CGameItem();
                        spellItem->Graphic = 0x1F2E;
                        spellItem->Count = ((int)j * 32) + (int)i + 1;

                        spellbook->AddItem(spellItem);
                    }
                }
            }

            break;
        }
        case 0x1D:
        {
            //house revision state, server sends this when player comes in range of a custom house
            uint32_t serial = ReadUInt32BE();
            uint32_t revision = ReadUInt32BE();

            CCustomHouse *house = g_CustomHousesManager.Get(serial);
            Info(Network, "searching house: 0x%08X 0x%08X", serial, revision);
            if (house != nullptr)
            {
                Info(Network, "house found: 0x%08X 0x%08X", house->Serial, house->Revision);
            }

            if (house == nullptr || house->Revision != revision)
            {
                CPacketCustomHouseDataReq(serial).Send();
            }
            else
            {
                house->Paste(g_World->FindWorldItem(serial));
            }

            break;
        }
        case 0x20:
        {
            uint32_t serial = ReadUInt32BE();
            uint8_t type = ReadUInt8();
            const uint16_t _graphic = ReadUInt16BE();
            (void)_graphic;
            const uint16_t _x = ReadUInt16BE();
            (void)_x;
            const uint16_t _y = ReadUInt16BE();
            (void)_y;
            const uint8_t _z = ReadUInt8();
            (void)_z;

            switch (type)
            {
                case CHUT_UPDATE:
                {
                    break;
                }
                case CHUT_REMOVE:
                {
                    break;
                }
                case CHUT_UPDATE_MULTI_POS:
                {
                    break;
                }
                case CHUT_CONSTRUCT_BEGIN:
                {
                    if (g_GumpManager.GetGump(0, 0, GT_CUSTOM_HOUSE) != nullptr)
                    {
                        break;
                    }

                    CGumpCustomHouse *gump = new CGumpCustomHouse(serial, 50, 50);

                    g_GumpManager.AddGump(gump);

                    break;
                }
                case CHUT_CONSTRUCT_END:
                {
                    g_GumpManager.CloseGump(serial, 0, GT_CUSTOM_HOUSE);
                    break;
                }
                default:
                    break;
            }

            break;
        }
        case 0x21:
        {
            for (int i = 0; i < 2; i++)
            {
                g_Ability[i] &= 0x7F;
                g_GumpManager.UpdateContent((int)i, 0, GT_ABILITY);
            }

            break;
        }
        case 0x22:
        {
            if (g_World == nullptr)
            {
                return;
            }

            Move(1);
            uint32_t serial = ReadUInt32BE();
            CGameCharacter *character = g_World->FindWorldCharacter(serial);

            if (character != nullptr)
            {
                int damage = ReadUInt8();

                CTextData *text = new CTextData();
                text->Unicode = false;
                text->Font = 3;
                text->Serial = serial;
                text->Color = (serial == g_PlayerSerial ? 0x0034 : 0x0021);
                text->Type = TT_OBJECT;
                text->Text = str_from(damage);
                text->GenerateTexture(0);
                text->SetX(text->m_TextSprite.Width / 2);
                int height = text->m_TextSprite.Height;

                CTextData *head = (CTextData *)character->m_DamageTextControl.Last();

                if (head != nullptr)
                {
                    height += head->GetY();

                    if (height > 0)
                    {
                        if (height > 100)
                        {
                            height = 0;
                        }

                        text->SetY(height);
                    }
                }

                character->m_DamageTextControl.Add(text);
                text->Timer = g_Ticks + DAMAGE_TEXT_NORMAL_DELAY;
            }

            break;
        }
        case 0x25:
        {
            // Spell icon activity state: the server reports which spells are
            // currently being cast so the matching icon gump can be tinted
            // until the spell finishes
            if (g_World == nullptr || Size - Pos() < 3)
            {
                break;
            }

            const uint16_t spellID = ReadUInt16BE();
            const bool active = ReadUInt8() != 0u;

            for (CGump *gump = (CGump *)g_GumpManager.m_Items; gump != nullptr;
                 gump = (CGump *)gump->m_Next)
            {
                if (gump->GumpType != GT_SPELL)
                {
                    continue;
                }

                CGumpSpell *spell = (CGumpSpell *)gump;
                if (spell->SpellID() == spellID && spell->Active != active)
                {
                    spell->Active = active;
                    spell->WantRedraw = true;
                }
            }

            CGumpSpell::SetSpellActive(spellID, active);

            break;
        }
        case 0x26:
        {
            uint8_t val = ReadUInt8();

            if (val > CST_FAST_UNMOUNT_AND_CANT_RUN)
            {
                val = 0;
            }

            g_SpeedMode = (CHARACTER_SPEED_TYPE)val;

            break;
        }
        case 0x27:
        {
            // TODO: new, identify version introduction
            break;
        }
        case 0x29:
        {
            // TODO: new, identify version introduction
            break;
        }
        case 0x2A:
        {
            // Race change offer: gender flag + race id, implicitly targeting
            // the receiving player. Opens the race change dialog.
            if (Size - Pos() < 2)
            {
                break;
            }

            const bool isFemale = ReadUInt8() != 0u;
            const uint8_t race = ReadUInt8();

            if (race < RT_HUMAN || race > RT_GARGOYLE)
            {
                TRACE(Network, "race change offer with invalid race: %d", race);
                break;
            }

            CGumpRaceChange *gump = g_GumpRaceChange;
            if (gump != nullptr)
            {
                g_GumpManager.RemoveGump(gump);
            }

            g_GumpManager.AddGump(new CGumpRaceChange(isFemale, race));
            break;
        }
        case 0x2B:
        {
            // Server-directed animation replay for a character matched by the
            // low 16 bits of its serial
            if (Size - Pos() < 4 || g_World == nullptr)
            {
                break;
            }

            const uint16_t serial = ReadUInt16BE();
            const uint8_t animID = ReadUInt8();
            const uint8_t frameCount = ReadUInt8();

            for (auto &entry : g_World->m_Map)
            {
                CGameObject *obj = entry.second;
                if (obj != nullptr && obj->NPC && (obj->Serial & 0xFFFF) == serial)
                {
                    CGameCharacter *character = (CGameCharacter *)obj;
                    character->SetAnimation(animID, 0, frameCount);
                    break;
                }
            }

            break;
        }
        default:
            break;
    }
}

PACKET_HANDLER(DenyWalk)
{
    if (g_Player == nullptr)
    {
        return;
    }

    g_Ping = 0;

    uint8_t sequence = ReadUInt8();
    uint16_t x = ReadUInt16BE();
    uint16_t y = ReadUInt16BE();
    uint8_t direction = ReadUInt8();
    char z = ReadUInt8();

    // Pre-2.0.0: the sequence 0xFF form is the queue-reset-only request — the
    // 1998 handler (0x459400 → Walk_TeleportPlayer 0x449a20) leaves the
    // coordinates untouched for it. For the position form the 1998 handler
    // runs its render/coordinate-update tail unconditionally after the apply
    // (the render tail commented out in Walker.cpp DenyWalk); UpdatePlayer's
    // UpdateDrawPos is crossuo's equivalent.
    if (g_Config.ProtocolClientVersion < CV_200)
    {
        if (sequence == 0xFF)
        {
            g_Walker.DenyWalk(sequence, -1, -1, -1);
        }
        else
        {
            g_Walker.DenyWalk(sequence, x, y, z);
            g_GameScreen.UpdateDrawPos = true;
        }
    }
    else
    {
        g_Walker.DenyWalk(sequence, x, y, z);
    }

    g_Player->Direction = direction & 0x87;

    g_World->MoveToTop(g_Player);
    g_Weather.Reset(); // a walk denial cancels server-side weather
}

PACKET_HANDLER(ConfirmWalk)
{
    if (g_Player == nullptr)
    {
        return;
    }

    uint8_t sequence = ReadUInt8();

    //player->SetDirection(newdir);

    // Pre-2.0.0 servers confirm a walk with the sequence byte only; the
    // notoriety byte does not exist on that wire (the 1998 client ignores it).
    // The handler frame stays 3 bytes (fixed-size table row), so skipping the
    // read leaves the framing intact.
    if (g_Config.ProtocolClientVersion >= CV_200)
    {
        uint8_t newnoto = ReadUInt8() & (~0x40);

        if ((newnoto == 0u) || newnoto >= 8)
        {
            newnoto = 0x01;
        }

        g_Player->Notoriety = newnoto;
    }

    g_Walker.ConfirmWalk(sequence);

    g_World->MoveToTop(g_Player);

#if defined(XUO_ASSISTANT)
    // xuoassist counted and printed every confirmed step made while hidden
    // with the stealth-step counter option on (mainscript.cpp AssistMove)
    if (g_Player->Hidden() && xuoassist::g_AssistantConfig.StealthStepCounter())
    {
        g_Player->StealthSteps++;
        xuoassist::g_Assistant.ClientPrint("Stealth steps: " + str_from(g_Player->StealthSteps));
    }
#endif
}

PACKET_HANDLER(OpenUrl)
{
    // the shard never drives the OS url handler on its own: show the url and
    // let the player decide (the gump auto-ignores after 60 seconds)
    const astr_t url = ReadString();
    Info(Client, "Shard url request: %s", url.c_str());
    // a pending confirm is replaced, so a second request is not swallowed by
    // AddGump's (type, serial) dedup
    g_GumpManager.CloseGump(0, 0, GT_OPEN_URL_CONFIRM);
    g_GumpManager.AddGump(new CGumpOpenUrlConfirm(url));
}

PACKET_HANDLER(Target)
{
#if defined(XUO_ASSISTANT)
    // the WaitTarget hook path (CTarget::CheckHook) or a playing macro
    // waiting on the target cursor consumes the cursor reply inside
    // SetData: the client keeps no open cursor and skips its own
    // processing (the consume parse reads a private reader over the same
    // buffer, the pass-through body re-parses from the shared reader)
    xuoassist::g_TargetReceived = true;
#endif

    if (!g_Target.SetData(*this))
    {
        return;
    }

    if (g_PartyHelperTimer > g_Ticks && (g_PartyHelperTarget != 0u))
    {
        g_Target.SendTargetObject(g_PartyHelperTarget);
        g_PartyHelperTimer = 0;
        g_PartyHelperTarget = 0;
    }
}

// The display core of the talk handlers (0x1C / 0xAE), extracted verbatim so
// the handlers and the assistant's direct prints/replace reprints render a
// line through the exact same code. Rendering only: the journal tap and the
// assistant filters stay in the wire handlers, nothing here re-enters packet
// processing.
void CPacketManager::DisplayTalkTextA(
    uint32_t serial,
    CGameObject *obj,
    const astr_t &name,
    astr_t text,
    uint16_t color,
    uint16_t font,
    uint8_t type)
{
    if (font >= g_FontManager.FontCount)
    {
        return;
    }

    Info(Network, "%s: %s", name.c_str(), text.c_str());

    if (type == ST_BROADCAST || /*type == ST_SYSTEM ||*/ serial == 0xFFFFFFFF || serial == 0u ||
        (str_lower(name) == "system" && obj == nullptr))
    {
        g_Game.CreateTextMessage(TT_SYSTEM, serial, (uint8_t)font, color, text);
    }
    else
    {
        if ((SPEECH_TYPE)type == ST_EMOTE)
        {
            color = g_ConfigManager.EmoteColor;
            text = "*" + text + "*";
        }

        if (obj != nullptr)
        {
            //reset
            obj->JournalPrefix = "";
            if (obj->GetName().empty())
            {
                obj->SetName(name.empty() ? text : name);
                if (obj->NPC)
                {
                    g_GumpManager.UpdateContent(serial, 0, GT_STATUSBAR);
                }
            }

            if ((SPEECH_TYPE)type == ST_SYSTEM)
            {
                obj->JournalPrefix = "You see: ";
            }
            else if (!obj->GetName().empty())
            {
                obj->JournalPrefix = obj->GetName() + ": ";
            }
        }

        g_Game.CreateTextMessage(TT_OBJECT, serial, (uint8_t)font, color, text);
    }
}

void CPacketManager::DisplayTalkTextW(
    uint32_t serial,
    CGameObject *obj,
    const astr_t &name,
    wstr_t text,
    uint16_t color,
    uint8_t type)
{
    Info(Network, "%s: %s", name.c_str(), str_from(text).c_str());

    if ((SPEECH_TYPE)type == ST_GUILD_CHAT)
    {
        type = ST_BROADCAST;
        color = g_ConfigManager.GuildMessageColor;
        text = L"[Guild][" + wstr_from(name) + L"]: " + text;
    }
    else if ((SPEECH_TYPE)type == ST_ALLIANCE_CHAT)
    {
        type = ST_BROADCAST;
        color = g_ConfigManager.AllianceMessageColor;
        text = L"[Alliance][" + wstr_from(name) + L"]: " + text;
    }

    if (type == ST_BROADCAST /*|| type == ST_SYSTEM*/ || serial == 0xFFFFFFFF || (serial == 0u) ||
        (str_lower(name) == "system" && obj == nullptr))
    {
        const uint8_t speechFont = uint8_t(g_ConfigManager.SpeechFont);
        g_Game.CreateUnicodeTextMessage(TT_SYSTEM, serial, speechFont, color, text);
    }
    else
    {
        if ((SPEECH_TYPE)type == ST_EMOTE && (color == 0u))
        {
            color = g_ConfigManager.EmoteColor;
        }

        if (obj != nullptr)
        {
            //reset
            obj->JournalPrefix = "";

            if (obj->GetName().empty())
            {
                obj->SetName(name.empty() ? str_from(text) : name);
                if (obj->NPC)
                {
                    g_GumpManager.UpdateContent(serial, 0, GT_STATUSBAR);
                }
            }

            if ((SPEECH_TYPE)type == ST_SYSTEM)
            {
                obj->JournalPrefix = "You see: ";
            }
            else if (!obj->GetName().empty())
            {
                obj->JournalPrefix = obj->GetName() + ": ";
            }
        }

        const uint8_t speechFont = uint8_t(g_ConfigManager.SpeechFont);
        g_Game.CreateUnicodeTextMessage(TT_OBJECT, serial, speechFont, color, text);
    }
}

PACKET_HANDLER(Talk)
{
    uint32_t serial = ReadUInt32BE();
    uint16_t graphic = ReadUInt16BE();
    SPEECH_TYPE type = (SPEECH_TYPE)ReadUInt8();
    uint16_t textColor = ReadUInt16BE();
    uint16_t font = ReadUInt16BE();
    auto name = ReadString(30);
    auto text = ReadString();

    if (serial == 0u && graphic == 0u && type == ST_NORMAL && font == 0xFFFF &&
        textColor == 0xFFFF && str_lower(name) == "system")
    {
        ServerTalkAcknowledge();
        return;
    }

    if (g_World == nullptr) // CHECK
    {
        if (g_GameState == GS_GAME_CONNECT)
        {
            if (Size > 44)
            {
                Ptr = Start + 44;
                g_ConnectionScreen.SetConnectionFailed(true);
                g_ConnectionScreen.SetTextA(text);
            }
        }
        return;
    }

    astr_t str;
    if (Size > 44)
    {
        Ptr = Start + 44;
        str = text; //ReadString();
    }

    CGameObject *obj = g_World->FindWorldObject(serial);
#if defined(XUO_ASSISTANT)
    // journal record for every spoken line, taken before any filter can drop
    // it; the filters see the packet's wire color, the font-color setting
    // below re-hues the displayed message only
    if (font < 10)
    {
        const uint16_t wireColor = textColor;
        xuoassist::CJournalMessage message(serial, wireColor, str);
        if (type == ST_BROADCAST || serial == 0xFFFFFFFF || serial == 0u ||
            (str_lower(name) == "system" && obj == nullptr))
        {
            message.Flags = xuoassist::JMT_SYSTEM;
        }
        else if (obj != nullptr)
        {
            if (serial == g_PlayerSerial)
            {
                message.Flags = xuoassist::JMT_MY;
            }
            else if (obj->GetName() == name && str != name)
            {
                uint16_t replaceFontColor = 0;
                if (xuoassist::g_AssistantConfig.GetCharactersFontColor(replaceFontColor))
                {
                    textColor = replaceFontColor;
                }
            }
        }

        xuoassist::g_AssistantEvents->OnJournalMessage(message);
        astr_t replacedText;
        uint16_t replacedColor = wireColor;
        if (xuoassist::g_AssistantConfig.CheckReplaceText(
                str, serial, wireColor, false, replacedText, replacedColor))
        {
            // the replacement takes the replaced line's place: rendered right
            // here with the reprint speech font (no packet)
            DisplayTalkTextA(serial, obj, name, replacedText, replacedColor, 3, (uint8_t)type);
            return;
        }
        if (xuoassist::g_AssistantConfig.CheckSpeechInFilter(str, wireColor))
        {
            return;
        }
    }
#endif
    DisplayTalkTextA(serial, obj, name, str, textColor, font, (uint8_t)type);
}

PACKET_HANDLER(UnicodeTalk)
{
    if (g_World == nullptr)
    {
        if (g_GameState == GS_GAME_CONNECT)
        {
            const uint32_t _serial = ReadUInt32BE();
            (void)_serial;
            const uint16_t _graphic = ReadUInt16BE();
            (void)_graphic;
            const auto _type = (SPEECH_TYPE)ReadUInt8();
            (void)_type;
            const uint16_t _textColor = ReadUInt16BE();
            (void)_textColor;
            const uint16_t _font = ReadUInt16BE();
            (void)_font;
            const uint32_t _language = ReadUInt32BE();
            (void)_language;

            auto name = ReadString();

            if (Size > 48)
            {
                Ptr = Start + 48;
                g_ConnectionScreen.SetConnectionFailed(true);
                g_ConnectionScreen.SetTextA(str_from(ReadWStringBE((Size - 48) / 2)));
            }
        }

        return;
    }

    uint32_t serial = ReadUInt32BE();
    uint16_t graphic = ReadUInt16BE();
    SPEECH_TYPE type = (SPEECH_TYPE)ReadUInt8();
    uint16_t textColor = ReadUInt16BE();
    uint16_t font = ReadUInt16BE();
    ReadUInt32BE(); // language code (not used for display)

    // Pre-2.0.0: the speaker name is a fixed 30-byte field (the 1998 handler
    // 0x47c1f0 reads it through the fixed-length reader — no NUL scan) and the
    // text is clamped to 0x800 bytes (0x400 UTF-16 chars).
    const bool legacyTalk = (g_Config.ProtocolClientVersion < CV_200);
    auto name = legacyTalk ? ReadString(30) : ReadString();

    if (serial == 0u && graphic == 0u && type == ST_NORMAL && font == 0xFFFF &&
        textColor == 0xFFFF && str_lower(name) == "system")
    {
        ServerTalkAcknowledge();
        return;
    }

    wstr_t str;
    if (Size > 48)
    {
        Ptr = Start + 48;
        size_t textLen = (Size - 48) / 2;
        if (legacyTalk && textLen > 0x400)
        {
            textLen = 0x400;
        }
        str = ReadWStringBE(textLen);
    }

    CGameObject *obj = g_World->FindWorldObject(serial);
#if defined(XUO_ASSISTANT)
    // same journal/filter/font-color tap as the ASCII talk; the filters see
    // the packet's wire color, the font-color setting below re-hues the
    // displayed message only
    if (!(serial == 0u && font == 0xFFFF && textColor == 0xFFFF))
    {
        const astr_t textA = str_from(str);
        const uint16_t wireColor = textColor;
        if (type == ST_GUILD_CHAT && name.length() != 0)
        {
            xuoassist::g_GuildManager.SetMemberName(serial, name); // (agents round)
        }

        xuoassist::CJournalMessage message(serial, wireColor, textA);
        if (type == ST_BROADCAST || serial == 0xFFFFFFFF || serial == 0u ||
            (str_lower(name) == "system" && obj == nullptr))
        {
            message.Flags = xuoassist::JMT_SYSTEM;
        }
        else if (obj != nullptr)
        {
            if (serial == g_PlayerSerial)
            {
                message.Flags = xuoassist::JMT_MY;
            }
            else if (obj->GetName() == name && textA != name)
            {
                uint16_t replaceFontColor = 0;
                if (xuoassist::g_AssistantConfig.GetCharactersFontColor(replaceFontColor))
                {
                    textColor = replaceFontColor;
                }
            }
        }

        xuoassist::g_AssistantEvents->OnJournalMessage(message);
        astr_t replacedText;
        uint16_t replacedColor = wireColor;
        if (xuoassist::g_AssistantConfig.CheckReplaceText(
                textA, serial, wireColor, true, replacedText, replacedColor))
        {
            // the replacement takes the replaced line's place, rendered here
            // with the reprint's speech-font look
            DisplayTalkTextW(
                serial, obj, name, wstr_from(replacedText), replacedColor, (uint8_t)type);
            return;
        }
        if (xuoassist::g_AssistantConfig.CheckSpeechInFilter(textA, wireColor))
        {
            return;
        }
    }
#endif
    DisplayTalkTextW(serial, obj, name, str, textColor, (uint8_t)type);
}

PACKET_HANDLER(ClientTalk)
{
    if (!g_AbyssPacket03First)
    {
        bool parse = true;

        if (Start[4] == 0x78)
        {
            Size = ReadInt16BE(2);
            Start += 4;
        }
        else if (Start[4] == 0x3C)
        {
            Size = ReadInt16BE(2);
            Start += 4;
        }
        else if (Start[4] == 0x25)
        {
            Size = 0x14;
            Start += 4;
        }
        else if (Start[4] == 0x2E)
        {
            Size = 0x0F;
            Start += 4;
        }
        else
        {
            parse = false;
        }

        if (parse)
        {
            OnPacket();
        }
    }

    g_AbyssPacket03First = false;
}

PACKET_HANDLER(MultiPlacement)
{
#if defined(XUO_ASSISTANT)
    // the WaitTarget hook path (CTarget::CheckHook) or a playing macro
    // waiting on the target cursor consumes the placement reply: the client
    // keeps no open cursor and skips its own processing. The consume parse
    // runs before the client world gate: the reply still reaches the cursor
    // mirror/hook state when the world is not up. A consumed reply skips the
    // client processing.
    xuoassist::g_TargetReceived = true;
    // SetMultiData captures the cursor id on both of its exits (the hook
    // mirror and the pass-through body) and leaves the reader consumed; a
    // capture here would read past the packet and clobber it with 0.
    const bool pass = g_Target.SetMultiData(*this);
#else
    // The cursor id is echoed by the 0x6C target reply: the 1998 handler
    // (0x45d9a0) stores it in the same slot its reply builder (0x45d630)
    // reads. Plain builds have no SetMultiData parse, so the capture only
    // happens here, over the untouched packet (the fixed-size id byte at
    // offset 0 is skipped).
    g_Target.CursorID = ReadUInt32BE(1);
    const bool pass = true;
#endif

    if (g_World == nullptr || !pass)
    {
        return;
    }
}

PACKET_HANDLER(GraphicEffect)
{
    if (g_World == nullptr)
    {
        return;
    }

    uint8_t type = ReadUInt8();

    if (type > 3)
    {
        if (type == 4 && *Start == 0x70)
        {
            Move(8);
            uint16_t val = ReadInt16BE();
#if defined(XUO_ASSISTANT)
            if (xuoassist::g_AssistantConfig.EffectEcho())
            {
                char text[512] = { 0 };
                snprintf(text, sizeof(text), "effectecho: type=%i mode=%i", type, val);

                xuoassist::CJournalMessage message(0xFFFFFFFF, 0x0000, text);
                message.Flags = xuoassist::JMT_SYSTEM;

                xuoassist::g_AssistantEvents->OnJournalMessage(message);
            }
#endif
            if (val > SET_TO_BLACK_VERY_FAST)
            {
                val = SET_TO_BLACK_VERY_FAST;
            }

            g_ScreenEffectManager.Use(SEM_SUNSET, (SCREEN_EFFECT_TYPE)val, true);
        }
#if defined(XUO_ASSISTANT)
        else if (xuoassist::g_AssistantConfig.EffectEcho())
        {
            char text[512] = { 0 };
            snprintf(text, sizeof(text), "effectecho: type=%i", type);

            xuoassist::CJournalMessage message(0xFFFFFFFF, 0x0000, text);
            message.Flags = xuoassist::JMT_SYSTEM;

            xuoassist::g_AssistantEvents->OnJournalMessage(message);
        }
#endif
        return;
    }

    uint32_t sourceSerial = ReadUInt32BE();
    uint32_t destSerial = ReadUInt32BE();
    uint16_t graphic = ReadUInt16BE();
    short sourceX = ReadInt16BE();
    short sourceY = ReadInt16BE();
    char sourceZ = ReadInt8();
    short destX = ReadInt16BE();
    short destY = ReadInt16BE();
    char destZ = ReadInt8();
    uint8_t speed = ReadUInt8();
    short duration = (short)ReadUInt8() * 50;
    //what is in 24-25 bytes?
    Move(2);
    uint8_t fixedDirection = ReadUInt8();
    uint8_t explode = ReadUInt8();

    uint32_t color = 0;
    uint32_t renderMode = 0;

    if (*Start != 0x70)
    {
        //0xC0
        color = ReadUInt32BE();
        renderMode = ReadUInt32BE() % 7;

        if (*Start == 0xC7)
        {
            /*
			0000: c7 03 00 13 82 2f 00 00 00 00 37 6a 05 d6 06 47 : ...../....7j...G
			0010: 15 05 d6 06 47 15 09 20 00 00 01 00 00 00 00 00 : ....G.. ........
			0020: 00 00 00 00 13 8d 00 01 00 00 00 13 82 2f 03 00 : ............./..
			0030: 00 -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- : .
			*/
        }
    }

#if defined(XUO_ASSISTANT)
    if (xuoassist::g_AssistantConfig.EffectEcho())
    {
        char text[512] = { 0 };
        snprintf(
            text,
            sizeof(text),
            "effectecho: type=%i src_serial=0x%08X src_x=%i src_y=%i src_z=%i "
            "dest_serial=0x%08X dest_x=%i dest_y=%i dest_z=%i graphic=0x%04X "
            "speed=%i duration=%i fixed=%i explode=%i color=%i render_mode=%i",
            type,
            sourceSerial,
            sourceX,
            sourceY,
            sourceZ,
            destSerial,
            destX,
            destY,
            destZ,
            graphic,
            speed,
            duration,
            fixedDirection,
            explode,
            color,
            renderMode);

        xuoassist::CJournalMessage message(0xFFFFFFFF, 0x0000, text);
        message.Flags = xuoassist::JMT_SYSTEM;

        xuoassist::g_AssistantEvents->OnJournalMessage(message);
    }
#endif

    CGameEffect *effect = nullptr;
    if (type == 0u) //Moving
    {
        effect = new CGameEffectMoving();

        if (speed == 0u)
        {
            speed++;
        }

        ((CGameEffectMoving *)effect)->MoveDelay = 20 / speed;
    }
    else
    {
        effect = new CGameEffect();
    }

    effect->EffectType = (EFFECT_TYPE)type;
    effect->Serial = sourceSerial;
    effect->DestSerial = destSerial;
    effect->Graphic = graphic;

    CGameCharacter *sourceObject = g_World->FindWorldCharacter(sourceSerial);

    if (sourceObject != nullptr)
    {
        effect->SetX(sourceObject->GetX());
        effect->SetY(sourceObject->GetY());
        effect->SetZ(sourceObject->GetZ());
    }
    else
    {
        effect->SetX(sourceX);
        effect->SetY(sourceY);
        effect->SetZ(sourceZ);
    }

    CGameCharacter *destObject = g_World->FindWorldCharacter(destSerial);

    if (destObject != nullptr)
    {
        effect->DestX = destObject->GetX();
        effect->DestY = destObject->GetY();
        effect->DestZ = destObject->GetZ();
    }
    else
    {
        effect->DestX = destX;
        effect->DestY = destY;
        effect->DestZ = destZ;
    }

    uintptr_t addressAnimData = (uintptr_t)g_FileManager.m_AnimdataMul.Start;

    if (addressAnimData != 0u)
    {
        ANIM_DATA *pad =
            (ANIM_DATA *)(addressAnimData + ((graphic * 68) + 4 * ((graphic / 8) + 1)));

        effect->Speed = pad->FrameInterval * 45;
        //effect->Speed = (pad->FrameInterval - effect->Speed) * 45;
    }
    else
    {
        effect->Speed = speed + 6;
    }

    effect->Duration = g_Ticks + duration;
    effect->FixedDirection = (fixedDirection != 0);
    effect->Explode = (explode != 0);

    effect->Color = (uint16_t)color;
    effect->RenderMode = renderMode;

    g_EffectManager.AddEffect(effect);
}

PACKET_HANDLER(DeathScreen)
{
    uint8_t action = ReadUInt8();

#if defined(XUO_ASSISTANT)
    if (g_World != nullptr)
    {
        // last-corpse bookkeeping: tracker point, last known position and
        // the 5-minute dead timer (assistant state, no client parallel)
        if (xuoassist::g_AssistantConfig.Tracker())
        {
            xuoassist::g_Assistant.Track(true, -1, -1);
        }

        xuoassist::g_LastPlayerCorpsePosition =
            xuoassist::CPoint2Di(g_Player->GetX(), g_Player->GetY());
        xuoassist::g_LastPlayerDeadTimer = g_Ticks + 300000; // ms: 5 min
    }

    // NoDeathScreen: the veto skips the whole client handler (screen effect,
    // weather/target reset, drag-gump close, death music, warmode exit,
    // death-screen timer); the dead print still fires
    if (g_World != nullptr && xuoassist::g_AssistantConfig.NoDeathScreen())
    {
        xuoassist::g_Assistant.ClientPrint("You are DEAD!");
        return;
    }
#endif

    if (action != 1)
    {
        g_GameScreen.SmoothScreenAction = 0;
        g_ScreenEffectManager.Use(SEM_SUNSET, SET_TO_BLACK, true);

        g_Weather.Reset();
        g_Target.Reset();

        g_GumpManager.CloseGump(0, 0, GT_DRAG);

        // Pre-2.0.0: the 1998 death branch (0x459ff0) closes every open gump
        // (the flag==1 branch only closes the resurrection menu, which crossuo
        // does not implement — the 0x2C answer sender is
        // CPacketResurrectChoice for the menu that would drive it).
        if (g_Config.ProtocolClientVersion < CV_200)
        {
            for (CGump *gump = (CGump *)g_GumpManager.m_Items; gump != nullptr;)
            {
                CGump *next = (CGump *)gump->m_Next;
                g_GumpManager.RemoveGump(gump);
                gump = next;
            }

            // a deleted gump may have owned the text-entry focus
            if (g_EntryPointer != &g_GameConsole)
            {
                g_EntryPointer = nullptr;
            }
        }

        if (g_ConfigManager.GetMusic())
        {
            g_Game.PlayMusic(42, true);
        }

        g_Game.ChangeWarmode(0);

        g_DeathScreenTimer = g_Ticks + DEATH_SCREEN_DELAY;
    }
}

// The apply-core of the play-sound handler (0x54), verbatim: the sound-echo
// journal line and the sound filter ran for every play (the filter has no
// injected-pass exemption), so the assistant's own sound calls run them too.
void CPacketManager::PlaySoundEffect(
    uint16_t index, uint16_t volume, uint16_t xCoord, uint16_t yCoord)
{
#if defined(XUO_ASSISTANT)
    if (g_World != nullptr)
    {
        if (xuoassist::g_AssistantConfig.SoundEcho())
        {
            char text[128] = { 0 };
            snprintf(
                text,
                sizeof(text),
                "soundecho: id=0x%04X volume=%i x=%i y=%i",
                index,
                volume,
                xCoord,
                yCoord);

            xuoassist::CJournalMessage message(0xFFFFFFFF, 0x0000, text);
            message.Flags = xuoassist::JMT_SYSTEM;

            xuoassist::g_AssistantEvents->OnJournalMessage(message);
        }

        if (xuoassist::g_AssistantConfig.CheckSoundInFilter(index))
        {
            return;
        }
    }
#endif
    g_Game.PlaySoundEffectAtPosition(index, xCoord, yCoord);
}

PACKET_HANDLER(PlaySoundEffect)
{
    Move(1);
    uint16_t index = ReadUInt16BE();
    const uint16_t _volume = ReadUInt16BE();
    (void)_volume;
    uint16_t xCoord = ReadUInt16BE(); // CHECK: unsigned for position?
    uint16_t yCoord = ReadUInt16BE();
    PlaySoundEffect(index, _volume, xCoord, yCoord);
}

PACKET_HANDLER(PlayMusic)
{
    uint16_t index;
    bool stop = false;

    if (Size - Pos() == 2)
    {
        // Legacy 3-byte "Play Midi Music" frame (0x6D cmd index);
        // cmd 0x1F + 0xFF is the stop-music command
        index = ReadUInt8();
        if (index == 0x1F)
        {
            stop = (ReadUInt8() == 0xFF);
        }
        else
        {
            Move(1);
        }
    }
    else
    {
        index = ReadUInt16BE();
    }

    Info(Network, "play music 0x%04X", index);
    if (stop)
    {
        g_SoundManager.StopMusic();
        return;
    }

    if (!g_ConfigManager.GetMusic() || !g_GameWindow.IsActive() ||
        g_ConfigManager.GetMusicVolume() < 1)
    {
        return;
    }

    g_Game.PlayMusic(index);
}

PACKET_HANDLER(DragAnimation)
{
    if (g_World == nullptr)
    {
        return;
    }

    uint16_t graphic = ReadUInt16BE();
    graphic += ReadUInt8(); //graphic increment

    uint16_t color = ReadUInt16BE();
    const uint16_t _count = ReadUInt16BE();
    (void)_count;
    uint32_t sourceSerial = ReadUInt32BE();
    short sourceX = ReadInt16BE();
    short sourceY = ReadInt16BE();
    char sourceZ = ReadInt8();
    uint32_t destSerial = ReadUInt32BE();
    short destX = ReadInt16BE();
    short destY = ReadInt16BE();
    char destZ = ReadInt8();

    if (graphic == 0x0EED)
    {
        graphic = 0x0EEF;
    }
    else if (graphic == 0x0EEA)
    {
        graphic = 0x0EEC;
    }
    else if (graphic == 0x0EF0)
    {
        graphic = 0x0EF2;
    }

    CGameCharacter *sourceObj = g_World->FindWorldCharacter(sourceSerial);

    if (sourceObj == nullptr)
    {
        sourceSerial = 0;
    }
    else
    {
        sourceX = sourceObj->GetX();
        sourceY = sourceObj->GetY();
        sourceZ = sourceObj->GetZ();
    }

    CGameCharacter *destObj = g_World->FindWorldCharacter(destSerial);

    if (destObj == nullptr)
    {
        destSerial = 0;
    }
    else
    {
        destX = destObj->GetX();
        destY = destObj->GetY();
        destZ = destObj->GetZ();
    }

    CGameEffect *effect = nullptr;

    uint8_t speed = 5;

    if ((sourceSerial == 0u) || (destSerial == 0u)) // A player or NPC puts an item into a container
    {
        effect = new CGameEffectMoving();
        effect->EffectType = EF_MOVING;
        effect->FixedDirection = true;

        ((CGameEffectMoving *)effect)->MoveDelay = 20 / speed;
    }
    else // The item was taken out of the container
    {
        effect = new CGameEffectDrag();
        effect->EffectType = EF_DRAG;
    }

    effect->Graphic = graphic;
    effect->Color = color;
    effect->Serial = sourceSerial;
    effect->DestSerial = destSerial;
    effect->SetX(sourceX);
    effect->SetY(sourceY);
    effect->SetZ(sourceZ);
    effect->DestX = destX;
    effect->DestY = destY;
    effect->DestZ = destZ;
    effect->Duration = g_Ticks + 5000;

    uintptr_t addressAnimData = (uintptr_t)g_FileManager.m_AnimdataMul.Start;

    if (addressAnimData != 0u)
    {
        ANIM_DATA *pad =
            (ANIM_DATA *)(addressAnimData + ((graphic * 68) + 4 * ((graphic / 8) + 1)));

        effect->Speed = pad->FrameInterval * 45;
    }
    else
    {
        effect->Speed = speed + 6;
    }

    g_EffectManager.AddEffect(effect);
}

PACKET_HANDLER(CorpseEquipment)
{
    if (g_World == nullptr)
    {
        return;
    }

    uint32_t cserial = ReadUInt32BE();

    uint8_t *end = Start + Size;

    int layer = ReadUInt8();

    while ((layer != 0) && Ptr < end)
    {
        uint32_t serial = ReadUInt32BE();

        CGameItem *obj = g_World->FindWorldItem(serial);

        if (obj != nullptr && obj->Container == cserial)
        {
            g_World->PutEquipment(obj, cserial, layer);
        }

        layer = ReadUInt8();
    }
}

PACKET_HANDLER(ASCIIPrompt)
{
#if defined(XUO_ASSISTANT)
    // the prompt hook runs pre-parse (MultiPlacement 0x99 shape): the reader
    // sits on the serial field and *Start is still the packet id, the entry
    // state the PromptManager expects; a playing macro waiting on the prompt
    // consumes the packet and the client keeps no prompt input state
    xuoassist::g_PromptReceived = true;
    if (!xuoassist::g_PromptManager.OnPacketReceived(*this))
    {
        return;
    }
#endif
    if (g_World == nullptr)
    {
        return;
    }

    g_ConsolePrompt = PT_ASCII;
    memcpy(&g_LastASCIIPrompt[0], &Start[0], 11);
}

PACKET_HANDLER(UnicodePrompt)
{
#if defined(XUO_ASSISTANT)
    xuoassist::g_PromptReceived = true;
    if (!xuoassist::g_PromptManager.OnPacketReceived(*this))
    {
        return;
    }
#endif
    if (g_World == nullptr)
    {
        return;
    }

    g_ConsolePrompt = PT_UNICODE;
    memcpy(&g_LastUnicodePrompt[0], &Start[0], 11);
}

PACKET_HANDLER(CharacterAnimation)
{
    if (g_World == nullptr)
    {
        return;
    }

    const auto serial = ReadUInt32BE();
    const auto action = ReadUInt16BE();
    const auto frameCount = ReadUInt16BE();
    const auto repeatMode = ReadUInt16BE();
    const bool forward = (ReadUInt8() == 0); // true - forward, false - backward
    const bool repeat = (ReadUInt8() != 0);
    const uint8_t delay = ReadUInt8();
#if defined(XUO_ASSISTANT)
    // DEVIATION: echo prints the parsed frame count rather than 0.
    if (xuoassist::g_AssistantConfig.AnimationEcho())
    {
        char text[256] = { 0 };
        snprintf(
            text,
            sizeof(text),
            "animationecho: serial=0x%08X action=%i count=%i "
            "repeat_mode=%i forward=%i repeat=%i delay=%i",
            serial,
            action,
            frameCount,
            repeatMode,
            static_cast<int>(forward),
            static_cast<int>(repeat),
            delay);

        xuoassist::CJournalMessage message(0xFFFFFFFF, 0x0000, text);
        message.Flags = xuoassist::JMT_SYSTEM;

        xuoassist::g_AssistantEvents->OnJournalMessage(message);
    }
#endif
    auto *obj = g_World->FindWorldCharacter(serial);
    if (obj != nullptr)
    {
        // the client refuses to animate characters held in a container;
        // the requested action plays raw here - anim.def group replaces are
        // applied later, during group resolution
        if (obj->Container == 0)
        {
            obj->SetAnimation(uint8_t(action), delay, frameCount, repeatMode, repeat, forward, repeat);
            obj->AnimationFromServer = true;
        }
    }
}

PACKET_HANDLER(NewCharacterAnimation)
{
    if (g_World == nullptr)
    {
        return;
    }

    const auto serial = ReadUInt32BE();
    auto *obj = g_World->FindWorldCharacter(serial);
    if (!obj)
    {
        return;
    }

    const uint16_t type = ReadUInt16BE();
    const uint16_t action = ReadUInt16BE();
    const uint8_t mode = ReadUInt8();
    uint16_t frameCount = 0;
    const auto group = g_AnimationManager.GetObjectNewAnimation(obj, type, action, mode, &frameCount);
    // the bow loop on the training dummy is a ping-pong play, not a repeat
    const bool pingPong = (type == 1 || type == 2) && obj->Graphic == 0x0015;
    obj->SetAnimation(group, 0, frameCount, 1, false, true, pingPong);
    obj->AnimationFromServer = true;
}

// The apply-core of the quest-arrow handler (0xBA): both the 6-byte and
// the 10-byte layouts read these same three fields.
void CPacketManager::DisplayQuestArrow(bool enabled, uint16_t x, uint16_t y)
{
    g_QuestArrow.Timer = g_Ticks + 1000;
    g_QuestArrow.Enabled = enabled;
    g_QuestArrow.X = x;
    g_QuestArrow.Y = y;
}

PACKET_HANDLER(DisplayQuestArrow)
{
    const bool enabled = (ReadUInt8() != 0);
    const uint16_t x = ReadUInt16BE();
    const uint16_t y = ReadUInt16BE();
    DisplayQuestArrow(enabled, x, y);
}

PACKET_HANDLER(ClientViewRange)
{
    g_ConfigManager.UpdateRange = ReadUInt8();
}

PACKET_HANDLER(KrriosClientSpecial)
{
    uint8_t type = ReadUInt8();
    if (type == 0xFE)
    {
        // reply after 5s delay for Razor ACK
        g_RazorNegotiateTimer = g_Ticks + 5000;
    }
    else if (type == 0x00)
    {
        // accepted
        Info(Network, "KrriosClientSpecial accepted");
    }
    else if (type == 0x01 || type == 0x02)
    {
        const bool locations = type == 0x01 ? ReadUInt8() : 0u;
        const int bytesPerEntry = locations != 0u ? 4 + 6 : 4;
        const int count = int(Size - 4) / bytesPerEntry;
        for (int i = 0; i < count; i++)
        {
            const auto serial = ReadUInt32BE();
            const auto x = ReadUInt16BE();
            const auto y = ReadUInt16BE();
            const auto map = ReadUInt8();
#if defined(XUO_ASSISTANT)
            xuoassist::XA_GUILD_MEMBER_INFO info;
            info.Serial = serial;
            info.X = x;
            info.Y = y;
            info.Map = map;
            xuoassist::g_AssistantEvents->OnGuildMemberInfo(info);
#endif
        }
    }
    else if (type == 0x03)
    {
        // runebook contents
    }
    else if (type == 0x04)
    {
        // guardline data
    }
    else if (type == 0xF0)
    {
    }
}

PACKET_HANDLER(RazorNegotiate)
{
    // RunUO/ServUO assistant negotiation: the payload is the server's
    // disallowed-assistant-features bitmask (high dword first).
    g_ServerAssistantFeatures = (uint64_t(ReadUInt32BE()) << 32) | ReadUInt32BE();
    Info(
        Network,
        "assistant negotiate: server disallowed features 0x%08x%08x",
        uint32_t(g_ServerAssistantFeatures >> 32),
        uint32_t(g_ServerAssistantFeatures));
    g_RazorNegotiateTimer = g_Ticks + 5000;
}

PACKET_HANDLER(AssistVersion)
{
    //uint32_t version = ReadUInt32BE();
    //CPacketAssistVersion(version, g_Config.ProtocolClientVersionString).Send();
}

PACKET_HANDLER(CharacterListNotification)
{
    g_Game.InitScreen(GS_DELETE);
    g_ConnectionScreen.SetType(CST_CHARACTER_LIST);
    g_ConnectionScreen.SetConnectionFailed(true);
    g_ConnectionScreen.SetErrorCode(ReadUInt8());
}

PACKET_HANDLER(ErrorCode)
{
    uint8_t errorCode = ReadUInt8();

    // Pre-2.0 game-socket case: 1998 (PktH_0x53_LoginError, 0x45c2d0) closes
    // the connecting dialog and reports the message over the character-list
    // screen, keeping the game socket so the user picks another character on
    // the same connection. Code 1 (character does not exist) also drops the
    // failed character from the list, shrinking the count (floor 0). The
    // character-list gump has no message slot, so both paths render the
    // reason through the shared CST_GAME_LOGIN error table below (same codes
    // 0-6, >7 falls back to 3, as in the 1998 default); its OK button lands
    // on GS_CHARACTER with the socket untouched.
    if (g_Config.ProtocolClientVersion < CV_200 && g_GameState == GS_GAME_CONNECT && errorCode == 1)
    {
        g_CharacterList.SetName(g_CharacterList.Selected, "");
        if (g_CharacterList.Count > 0)
        {
            g_CharacterList.Count--;
        }
    }

    g_Game.InitScreen(GS_DELETE);
    g_ConnectionScreen.SetType(CST_GAME_LOGIN);
    g_ConnectionScreen.SetErrorCode(errorCode);

    if (errorCode > 7)
    {
        g_ConnectionScreen.SetErrorCode(3);
    }
}

PACKET_HANDLER(AttackCharacter)
{
    g_LastAttackObject = ReadUInt32BE();

    if (g_LastAttackObject != 0 && g_World != nullptr)
    {
        CGameCharacter *obj = g_World->FindWorldCharacter(g_LastAttackObject);

        if (obj != nullptr && (obj->MaxHits == 0))
        {
            CPacketStatusRequest(g_LastAttackObject).Send();
        }
    }
}

// The apply-core of the season handler (0xBC), verbatim from the clamp down.
// The assistant season mirror and the season filter stay in the wire handler.
void CPacketManager::SetSeason(uint8_t season, uint8_t music)
{
    if (season > ST_DESOLATION)
    {
        season = 0;
    }

    if ((g_Player->IsDead() /*|| g_Season == ST_DESOLATION*/) &&
        (SEASON_TYPE)season != ST_DESOLATION)
    {
        return;
    }

    g_OldSeason = (SEASON_TYPE)season;
    g_OldSeasonMusic = music;

    if (g_Season == ST_DESOLATION)
    {
        g_OldSeasonMusic = DEATH_MUSIC_INDEX;
    }

    g_Game.ChangeSeason((SEASON_TYPE)season, g_OldSeasonMusic);
}

PACKET_HANDLER(Season)
{
    if (g_World == nullptr)
    {
        return;
    }

    uint8_t season = ReadUInt8();
    const uint8_t music = ReadUInt8();

#if defined(XUO_ASSISTANT)
    // the assistant keeps the season report mirrored for its season controls;
    xuoassist::g_Season.Index = season;
    xuoassist::g_Season.Music = music;
    if (xuoassist::g_AssistantConfig.SeasonFilter())
    {
        return;
    }
#endif

    SetSeason(season, music);
}

PACKET_HANDLER(DisplayDeath)
{
    if (g_World == nullptr)
    {
        return;
    }

    auto serial = ReadUInt32BE();
    const auto corpseSerial = ReadUInt32BE();
#if defined(XUO_ASSISTANT)
    // the assistant tracks the last corpse for the auto-open feature; it runs
    // for every 0xAF, not only for characters still found
    xuoassist::g_LastCorpseObject = corpseSerial;
    if (xuoassist::g_AssistantConfig.CorpsesAutoopen())
    {
        g_CorpseManager.AddAutoOpen(
            corpseSerial, (int)(g_Ticks + xuoassist::g_AssistantConfig.CorpseKeepDelay()));
    }
#endif
    const auto running = ReadUInt32BE();
    auto *owner = g_World->FindWorldCharacter(serial);
    if (owner == nullptr)
    {
        return;
    }

    serial |= 0x80000000;
    g_World->ReplaceObject(owner, serial);
    if (corpseSerial != 0)
    {
        g_CorpseManager.Add(CCorpse(corpseSerial, serial, owner->Direction, running != 0));
    }

    const auto group = g_AnimationManager.GetDieGroupIndex(owner->Graphic, running != 0, true);
    owner->SetAnimation(group, 0, 5, 1, false, false);
    owner->AnimIndex = 0;
}

PACKET_HANDLER(OpenChat)
{
    uint8_t newbuf[4] = { 0xf0, 0x00, 0x04, 0xff };
    g_Game.Send(newbuf, 4);
}

PACKET_HANDLER(DisplayClilocString)
{
    if (g_World == nullptr)
    {
        return;
    }

    const uint32_t serial = ReadUInt32BE();
    const uint16_t graphic = ReadUInt16BE();
    const uint8_t type = ReadUInt8();
    uint16_t color = ReadUInt16BE();
    uint8_t font = (uint8_t)ReadUInt16BE();
    uint32_t cliloc = ReadUInt32BE();
    (void)graphic;
#if !defined(XUO_ASSISTANT)
    (void)type;
#endif
    if (!g_FontManager.UnicodeFontExists(font))
    {
        font = uint8_t(g_ConfigManager.ChatFont);
    }

    if (*Start == 0xCC)
    {
        ReadUInt8();
    }

    auto name = ReadString(30);
    wstr_t affix;
    if (*Start == 0xCC)
    {
        affix = wstr_from_utf8(ReadString());
    }

    auto wc = ReadWStringLE();
    auto text = g_ClilocManager.ParseArgumentsToClilocString(cliloc, false, wc);
    text += affix;

    CGameObject *obj = g_World->FindWorldObject(serial);
#if defined(XUO_ASSISTANT)
    // a journal record for every spoken line, taken before any filter can
    // drop it; the filters see the packet's wire color, the font-color
    // setting below re-hues the displayed message only
    const astr_t textA = str_from(text);
    const uint16_t wireColor = color;
    xuoassist::CJournalMessage journal(serial, wireColor, textA);
    if (serial == 0xFFFFFFFF || (serial == 0u) || (str_lower(name) == "system" && obj == nullptr))
    {
        journal.Flags = xuoassist::JMT_SYSTEM;
    }
    else if (obj != nullptr)
    {
        if (serial == g_PlayerSerial)
        {
            journal.Flags = xuoassist::JMT_MY;
        }
        else if (obj->GetName() == name && textA != name)
        {
            uint16_t fontColor = 0;
            if (xuoassist::g_AssistantConfig.GetCharactersFontColor(fontColor))
            {
                color = fontColor;
            }
        }
    }
    xuoassist::g_AssistantEvents->OnJournalMessage(journal);
    astr_t replacedText;
    uint16_t replacedColor = wireColor;
    if (xuoassist::g_AssistantConfig.CheckReplaceText(
            textA, serial, wireColor, true, replacedText, replacedColor))
    {
        // the replacement takes the replaced line's place; it renders with unicode
        // talk semantics
        DisplayTalkTextW(serial, obj, name, wstr_from(replacedText), replacedColor, type);
        return;
    }
    if (xuoassist::g_AssistantConfig.CheckSpeechInFilter(textA, wireColor))
    {
        return;
    }
#endif
    if (/*type == ST_BROADCAST || type == ST_SYSTEM ||*/ serial == 0xFFFFFFFF || (serial == 0u) ||
        (str_lower(name) == "system" && obj == nullptr))
    {
        g_Game.CreateUnicodeTextMessage(TT_SYSTEM, serial, font, color, text);
    }
    else
    {
        /*if (type == ST_EMOTE)
		{
			color = ConfigManager.EmoteColor;
			str = L"*" + str + L"*";
		}*/
        if (obj != nullptr)
        {
            if (name.length() == 0u)
            {
                obj->JournalPrefix = "You see: ";
            }
            else
            {
                obj->JournalPrefix = name + ": ";
                obj->SetName(name);
                if (obj->NPC)
                {
                    g_GumpManager.UpdateContent(serial, 0, GT_STATUSBAR);
                }
            }
        }
        g_Game.CreateUnicodeTextMessage(TT_OBJECT, serial, font, color, text);
    }
}

PACKET_HANDLER(MegaCliloc)
{
    if (g_World == nullptr)
    {
        return;
    }

    uint16_t unknown = ReadUInt16BE();
    if (unknown > 1)
    {
        return;
    }

    uint32_t serial = ReadUInt32BE();
    Move(2);
    uint32_t clilocRevision = ReadUInt32BE();

    uint8_t *end = Start + Size;
    std::vector<wstr_t> list;
    while (Ptr < end)
    {
        uint32_t cliloc = ReadUInt32BE();
        if (cliloc == 0u)
        {
            break;
        }

        const int len = ReadInt16BE();
        wstr_t argument;
        if (len > 0)
        {
            argument = ReadWStringLE(len / 2);
        }

        DEBUG(Network, "Cliloc: 0x%08X len=%i arg=%s", cliloc, len, str_from(argument).c_str());
        auto str = g_ClilocManager.ParseArgumentsToClilocString(cliloc, true, argument);
        DEBUG(Network, "Cliloc: argstr=%s", str_from(str).c_str());

        bool canAdd = true;
        for (const wstr_t &tempStr : list)
        {
            if (tempStr == str)
            {
                canAdd = false;
                break;
            }
        }

        if (canAdd)
        {
            list.push_back(str);
        }
    }

    CGameItem *container = nullptr;
    CGameObject *obj = g_World->FindWorldObject(serial);
    if (obj != nullptr)
    {
        container = g_World->FindWorldItem(obj->Container);
    }

    bool inBuyList = false;
    if (container != nullptr)
    {
        inBuyList =
            (container->Layer == OL_BUY || container->Layer == OL_BUY_RESTOCK ||
             container->Layer == OL_SELL);
    }

    bool first = true;
    wstr_t name;
    wstr_t data;
    if (!list.empty())
    {
        for (const wstr_t &str : list)
        {
            if (first)
            {
                name = str;
                if (obj != nullptr && !obj->NPC)
                {
                    obj->SetName(str_from(str));
                    obj->GenerateObjectHandlesTexture(str);
                }

                first = false;
            }
            else
            {
                if (data.length() != 0u)
                {
                    data += L"\n";
                }

                data += str;
            }
        }
    }

#if defined(XUO_ASSISTANT)
    // object-properties mirror: `name` is the first unique line and `message`
    // is the name prepended to the joined remaining lines (old event payload)
    xuoassist::g_AssistantEvents->OnMegaCliloc(
        serial,
        clilocRevision,
        str_from(name),
        str_from(data.length() != 0u ? name + L"\n" + data : name));
#endif

    g_ObjectPropertiesManager.Add(serial, CObjectProperty(serial, clilocRevision, name, data));
    if (obj != nullptr && g_ToolTip.m_Object == obj)
    {
        g_ObjectPropertiesManager.Reset();
    }

    if (inBuyList && container->Serial != 0u)
    {
        CGumpShop *gump = (CGumpShop *)g_GumpManager.GetGump(container->Serial, 0, GT_SHOP);
        if (gump != nullptr)
        {
            CGUIHTMLGump *htmlGump = gump->m_ItemList[0];
            for (CBaseGUI *shopItem = (CBaseGUI *)htmlGump->m_Items; shopItem != nullptr;
                 shopItem = (CBaseGUI *)shopItem->m_Next)
            {
                if (shopItem->Type == GOT_SHOPITEM && shopItem->Serial == serial &&
                    ((CGUIShopItem *)shopItem)->NameFromCliloc)
                {
                    CGUIShopItem *si = (CGUIShopItem *)shopItem;
                    int oldHeight = si->GetSize().Height;

                    si->Name = str_from(name);
                    si->CreateNameText();
                    si->UpdateOffsets();

                    int delta = si->GetSize().Height - oldHeight;
                    if ((delta != 0) && shopItem->m_Next != nullptr)
                    {
                        for (CBaseGUI *shopItem2 = (CBaseGUI *)shopItem->m_Next;
                             shopItem2 != nullptr;
                             shopItem2 = (CBaseGUI *)shopItem2->m_Next)
                        {
                            if (shopItem2->Type == GOT_SHOPITEM)
                            {
                                ((CGUIShopItem *)shopItem2)
                                    ->SetY(((CGUIShopItem *)shopItem2)->GetY() + delta);
                            }
                        }
                    }

                    break;
                }
            }

            htmlGump->CalculateDataSize();
        }
    }
}

PACKET_HANDLER(Damage)
{
    if (g_World == nullptr)
    {
        return;
    }

    uint32_t serial = ReadUInt32BE();
    CGameCharacter *character = g_World->FindWorldCharacter(serial);

    if (character != nullptr)
    {
        int damage = ReadUInt16BE();

        if (damage != 0) // no overhead text for zero damage
        {
            CTextData *text = new CTextData();
            text->Unicode = false;
            text->Font = 3;
            text->Serial = serial;
            text->Color = (serial == g_PlayerSerial ? 0x0034 : 0x0021);
            text->Type = TT_OBJECT;
            text->Text = str_from(damage);
            text->GenerateTexture(0);
            text->SetX(text->m_TextSprite.Width / 2);
            int height = text->m_TextSprite.Height;

            CTextData *head = (CTextData *)character->m_DamageTextControl.Last();

            if (head != nullptr)
            {
                height += head->GetY();

                if (height > 0)
                {
                    if (height > 100)
                    {
                        height = 0;
                    }

                    text->SetY(height);
                }
            }

            character->m_DamageTextControl.Add(text);
            text->Timer = g_Ticks + DAMAGE_TEXT_NORMAL_DELAY;
        }
    }
}

PACKET_HANDLER(BuffDebuff)
{
    if (g_World == nullptr)
    {
        return;
    }

    /*
	df
	00 2e
	00 00 2b b5
	04 04
	00 01
	00 00 00 00 04 04 00 01 00 00 00 00
	01 ca
	00 00 00
	00 10 6a 6b
	00 10 6a 6c
	00 00 00 00
	00 00
	00 00
	00 00



	df
	00 46
	00 00 2b b5
	04 05
	00 01
	00 00 00 00 04 05 00 01 00 00 00 00
	00 85
	00 00 00
	00 10 6a 66
	00 10 56 82
	00 00 00 00
	00 01
	00 00
	09 00 2b 00 20 00 39 00 20 00 41 00 72 00 6d 00 6f 00 72 00 00 00
	00 01
	00 00




	Buffs And Attributes Packet.
	from server
	byte    ID (DF)
	word    Packet Size
	dword    Player Serial
	word    Buff Type
	(
	BonusStr = 0x01, BonusDex = 0x02, BonusInt = 0x03, BonusHits = 0x07, BonusStamina = 0x08, BonusMana = 0x09,
	RegenHits = 0x0A, RegenStam = 0x0B, RegenMana = 0x0C, NightSight = 0x0D, Luck = 0x0E, ReflectPhysical = 0x10,
	EnhancePotions = 0x11, AttackChance = 0x12, DefendChance = 0x13, SpellDamage = 0x14, CastRecovery = 0x15,
	CastSpeed = 0x16, ManaCost = 0x17, ReagentCost = 0x18, WeaponSpeed = 0x19, WeaponDamage = 0x1A,
	PhysicalResistance = 0x1B, FireResistance = 0x1C, ColdResistance = 0x1D, PoisonResistance = 0x1E,
	EnergyResistance = 0x1F, MaxPhysicalResistance = 0x20, MaxFireResistance = 0x21, MaxColdResistance = 0x22,
	MaxPoisonResistance = 0x23, MaxEnergyResistance = 0x24, AmmoCost = 0x26, KarmaLoss = 0x28, 0x3EA+ = buff icons
	)

	word    Buffs Count

	loop    Buffs >>>
	word    Source Type
	(
	0 = Character, 50 = two-handed weapon, 53 = one-handed weapon or spellbook, 54 = shield or ranged weapon,
	55 = shoes, 56 = pants or legs, 58 = helm or hat, 59 = gloves, 60 = ring, 61 = talisman, 62 = necklace or gorget,
	64 = waist, 65 = inner torso, 66 = bracelet, 69 = middle torso, 70 = earring, 71 = arms, 72 = cloak or quiver,
	74 = outer torso, 1000 = spells
	)

	word    0x00
	word    Buff Icon ID (0 for attributes)
	word    Buff Queue Index (Delta Value for attributes)
	dword    0x00
	word    Buff Duration in seconds (0 for attributes)
	byte[3]    0x00
	dword    Buff Title Cliloc
	dword    Buff Secondary Cliloc (0 for attributes)
	dword    Buff Third Cliloc (0 for attributes)
	word    Primary Cliloc Arguments Length (0 for attributes)
	uint8_t[*]    Primary Cliloc Arguments
	word    Secondary Cliloc Arguments Length (0 for attributes)
	uint8_t[*]    Secondary Cliloc Arguments
	word    Third Cliloc Arguments Length (0 for attributes)
	uint8_t[*]    Third Cliloc Arguments
	endloop    Buffs <<<<
	*/

    const int tableCount = 126;

    static const uint16_t table[tableCount] = {
        0x754C, 0x754A, 0x0000, 0x0000, 0x755E, 0x7549, 0x7551, 0x7556, 0x753A, 0x754D, 0x754E,
        0x7565, 0x753B, 0x7543, 0x7544, 0x7546, 0x755C, 0x755F, 0x7566, 0x7554, 0x7540, 0x7568,
        0x754F, 0x7550, 0x7553, 0x753E, 0x755D, 0x7563, 0x7562, 0x753F, 0x7559, 0x7557, 0x754B,
        0x753D, 0x7561, 0x7558, 0x755B, 0x7560, 0x7541, 0x7545, 0x7552, 0x7569, 0x7548, 0x755A,
        0x753C, 0x7547, 0x7567, 0x7542, 0x758A, 0x758B, 0x758C, 0x758D, 0x0000, 0x758E, 0x094B,
        0x094C, 0x094D, 0x094E, 0x094F, 0x0950, 0x753E, 0x5011, 0x7590, 0x7591, 0x7592, 0x7593,
        0x7594, 0x7595, 0x7596, 0x7598, 0x7599, 0x759B, 0x759C, 0x759E, 0x759F, 0x75A0, 0x75A1,
        0x75A3, 0x75A4, 0x75A5, 0x75A6, 0x75A7, 0x75C0, 0x75C1, 0x75C2, 0x75C3, 0x75C4, 0x75F2,
        0x75F3, 0x75F4, 0x75F5, 0x75F6, 0x75F7, 0x75F8, 0x75F9, 0x75FA, 0x75FB, 0x75FC, 0x75FD,
        0x75FE, 0x75FF, 0x7600, 0x7601, 0x7602, 0x7603, 0x7604, 0x7605, 0x7606, 0x7607, 0x7608,
        0x7609, 0x760A, 0x760B, 0x760C, 0x760D, 0x760E, 0x760F, 0x7610, 0x7611, 0x7612, 0x7613,
        0x7614, 0x7615, 0x75C5, 0x75F6, 0x761B
    };

    const uint16_t buffIconStart = 0x03E9; //0x03EA ???
    const uint32_t _serial = ReadUInt32BE();
    (void)_serial; // consumed only by the assistant buff mirror below
    uint16_t iconID = ReadUInt16BE() - buffIconStart;
    if (iconID < tableCount) //buff
    {
        CGumpBuff *gump = (CGumpBuff *)g_GumpManager.UpdateGump(0, 0, GT_BUFF);
        const uint16_t mode = ReadUInt16BE();

        // parsed ahead of the buff-window guard: the assistant mirror fires
        // for own buffs whether or not the buff window gump exists, and the
        // reads themselves have no client side effect
        uint16_t timer = 0;
        uint32_t titleCliloc = 0;
        uint32_t descriptionCliloc = 0;
        uint32_t wtfCliloc = 0;
        if (mode != 0u)
        {
            Move(12);

            timer = ReadUInt16BE();

            Move(3);

            titleCliloc = ReadUInt32BE();
            descriptionCliloc = ReadUInt32BE();
            wtfCliloc = ReadUInt32BE();

            Move(4);
        }

#if defined(XUO_ASSISTANT)
        if (_serial == g_PlayerSerial)
        {
            // the script-visible buff mirror
            if (mode != 0u)
            {
                xuoassist::g_AssistantEvents->OnBuffAdd(
                    table[iconID], timer, xuoassist::AssistantBuffName(iconID));
            }
            else
            {
                xuoassist::g_AssistantEvents->OnBuffRemove(table[iconID]);
            }
        }
#endif

        if (gump != nullptr)
        {
            if (mode != 0u)
            {
                auto title = g_ClilocManager.Cliloc(g_Language)->GetW(titleCliloc, true);
                wstr_t description;
                wstr_t wtf;

                if (descriptionCliloc != 0u)
                {
                    auto arguments = ReadWStringLE();
                    description = L'\n' + g_ClilocManager.ParseArgumentsToClilocString(
                                              descriptionCliloc, true, arguments);

                    if (description.length() < 2)
                    {
                        description = {};
                    }
                }

                if (wtfCliloc != 0u)
                {
                    wtf = L'\n' + g_ClilocManager.Cliloc(g_Language)->GetW(wtfCliloc, true);
                }

                auto text = L"<left>" + title + description + wtf + L"</left>";
                gump->AddBuff(table[iconID], timer, text);
            }
            else
            {
                gump->DeleteBuff(table[iconID]);
            }
        }
    }
}

PACKET_HANDLER(SecureTrading)
{
#if defined(XUO_ASSISTANT)
    // wait-flag for scripts/macros waiting on the trade window; set before
    // any parse or world gate (BuyList 0x74 precedent)
    xuoassist::g_TradeReceived = true;
#endif
    if (g_World == nullptr)
    {
        return;
    }

    CGumpSecureTrading *gump = nullptr;

    const uint8_t type = ReadUInt8();
    const uint32_t serial = ReadUInt32BE();
    if (type == SECURE_TRADE_OPEN)
    {
        const uint32_t id1 = ReadUInt32BE();
        const uint32_t id2 = ReadUInt32BE();
        const uint8_t hasName = ReadUInt8();
        gump = new CGumpSecureTrading(id1, 0, 0, id1, id2);
        CGameObject *obj = g_World->FindWorldObject(id1);
        if (obj != nullptr)
        {
            obj = obj->GetTopObject()->FindSecureTradeBox();
            if (obj != nullptr)
            {
                obj->Clear();
            }
        }

        obj = g_World->FindWorldObject(id2);
        if (obj != nullptr)
        {
            obj = obj->GetTopObject()->FindSecureTradeBox();
            if (obj != nullptr)
            {
                obj->Clear();
            }
        }

        if ((hasName != 0u) && (*Ptr != 0u))
        {
            gump->Text = ReadString();
        }
        g_GumpManager.AddGump(gump);
#if defined(XUO_ASSISTANT)
        // trade record; the client parse consumed the optional name, so the
        // record reuses gump->Text (empty when the server sent none)
        xuoassist::g_TradeManager.OnTradeAction(
            type, serial, id1, id2, (hasName != 0u) ? gump->Text : astr_t());
#endif
    }
    else if (type == SECURE_TRADE_CLOSE)
    {
        g_GumpManager.CloseGump(serial, 0, GT_TRADE);
#if defined(XUO_ASSISTANT)
        xuoassist::g_TradeManager.OnTradeAction(type, serial, 0, 0, {});
#endif
    }
    else if (type == SECURE_TRADE_CHANGE)
    {
        const uint32_t id1 = ReadUInt32BE();
        const uint32_t id2 = ReadUInt32BE();
        gump = (CGumpSecureTrading *)g_GumpManager.UpdateGump(serial, 0, GT_TRADE);
        if (gump != nullptr)
        {
            gump->StateMine = (id1 != 0);
            gump->StateOpponent = (id2 != 0);
        }
#if defined(XUO_ASSISTANT)
        // checkbox record: id1/id2 are the two check states (the record
        // updates even when the client gump is gone)
        xuoassist::g_TradeManager.OnTradeAction(type, serial, id1, id2, {});
#endif
    }
    else if (type == SECURE_TRADE_UPDATE_THEIRS || type == SECURE_TRADE_UPDATE_MINE)
    {
        gump = (CGumpSecureTrading *)g_GumpManager.UpdateGump(serial, 0, GT_TRADE);
        if (gump != nullptr)
        {
            // one gold/platinum pair per packet; the sub-command tells whose
            // ledger it belongs to (3 = opponent's, 4 = ours)
            const uint32_t gold = ReadUInt32BE();
            const uint32_t platinum = ReadUInt32BE();
            if (type == SECURE_TRADE_UPDATE_THEIRS)
            {
                gump->HisGold = gold;
                gump->HisPlatinum = platinum;
            }
            else
            {
                gump->Gold = gold;
                gump->Platinum = platinum;
            }
        }
    }

    if (gump != nullptr)
    {
        gump->WantUpdateContent = true;
    }
}

PACKET_HANDLER(TextEntryDialog)
{
    if (g_World == nullptr)
    {
        return;
    }

    uint32_t serial = ReadUInt32BE();
    uint8_t parentID = ReadUInt8();
    uint8_t buttonID = ReadUInt8();

    short textLen = ReadInt16BE();
    auto text = ReadString(textLen);

    bool haveCancel = ReadUInt8() == 0u;
    uint8_t variant = ReadUInt8();
    int maxLength = ReadUInt32BE();

    short descLen = ReadInt16BE();
    auto desc = ReadString(descLen);

    CGumpTextEntryDialog *gump =
        new CGumpTextEntryDialog(serial, 143, 172, variant, maxLength, text, desc);
    gump->NoClose = haveCancel;
    gump->ParentID = parentID;
    gump->ButtonID = buttonID;

    g_GumpManager.AddGump(gump);
}

PACKET_HANDLER(OpenMenu)
{
    if (g_World == nullptr)
    {
        return;
    }

#if defined(XUO_ASSISTANT)
    // wait-flag for scripts/macros waiting on the menu gump; set before the
    // agent's own world gate
    xuoassist::g_MenuReceived = true;
#endif

    uint32_t serial = ReadUInt32BE();
    uint32_t id = ReadUInt16BE();
    uint8_t nameLen = ReadUInt8();
    const auto menuName = ReadString(nameLen);
    uint8_t count = ReadUInt8();
    const bool colorMenu = (unpack16(Ptr) != 0u); //menu/gray menu

    // the entries are parsed once; the menu gumps below and the menu agent
    // record both consume the parsed list
    struct MenuEntry
    {
        uint16_t Graphic;
        uint16_t Color;
        astr_t Name;
    };
    std::vector<MenuEntry> entries;

    for (int i = 0; i < count; i++)
    {
        uint16_t graphic = ReadUInt16BE();
        uint16_t color = ReadUInt16BE();
        nameLen = ReadUInt8();
        const auto entryName = ReadString(nameLen);
        entries.push_back({ graphic, color, entryName });
    }

#if defined(XUO_ASSISTANT)
    // send items to the agent, if it consumes we skip the handling on client side
    std::vector<xuoassist::CMenuItem> menuItems;
    for (int i = 0; i < count; i++)
    {
        menuItems.push_back(
            xuoassist::CMenuItem(i + 1, entries[i].Graphic, entries[i].Color, entries[i].Name));
    }
    if (!xuoassist::g_MenuManager.OnMenuReceived(
            serial, (uint16_t)id, menuName, !colorMenu, menuItems))
    {
        return;
    }
#endif

    if (colorMenu) //menu
    {
        CGumpMenu *gump = new CGumpMenu(serial, id, 0, 0);
        gump->Add(new CGUIGumppic(0x0910, 0, 0));
        gump->Add(new CGUIColoredPolygone(0, 0, 40, 42, 217, 49, 0xFF000001));

        CGUIText *text = (CGUIText *)gump->Add(new CGUIText(0x0386, 39, 18));
        text->CreateTextureA(1, menuName, 200, TS_LEFT, UOFONT_FIXED);

        CGUIHTMLGump *htmlGump = (CGUIHTMLGump *)gump->Add(
            new CGUIHTMLGump(CGumpMenu::ID_GM_HTMLGUMP, 0, 40, 42, 217, 49, false, true));
        htmlGump->Initalize(true);
        htmlGump->Add(new CGUIShader(&g_ColorizerShader, true));

        int posX = 0;
        for (int i = 0; i < count; i++)
        {
            const MenuEntry &entry = entries[i];
            CSize size = g_Game.GetStaticArtDimension(entry.Graphic);
            if ((size.Width != 0) && (size.Height != 0))
            {
                int posY = size.Height;

                if (posY >= 47)
                {
                    posY = 0;
                }
                else
                {
                    posY = ((47 - posY) / 2);
                }

                htmlGump->Add(new CGUIMenuObject(
                    (int)i + 1, entry.Graphic, entry.Color, posX, posY, entry.Name));

                posX += size.Width;
            }
        }

        htmlGump->Add(new CGUIShader(&g_ColorizerShader, false));
        htmlGump->CalculateDataSize();
        gump->m_TextObject = (CGUIText *)gump->Add(new CGUIText(0x0386, 42, 105));
        //gump->m_TextObject->CreateTextureA(1, name, 200, TS_LEFT, UOFONT_FIXED); // Nothing to create at the moment
        g_GumpManager.AddGump(gump);
    }
    else //gray menu
    {
        int x = (g_GameWindow.GetSize().Width / 2) - 200;
        int y = (g_GameWindow.GetSize().Height / 2) - ((121 + (count * 21)) / 2);

        CGumpGrayMenu *gump = new CGumpGrayMenu(serial, id, x, y);
        CGUIResizepic *background =
            (CGUIResizepic *)gump->Add(new CGUIResizepic(0, 0x13EC, 0, 0, 400, 11111));
        CGUIText *text = (CGUIText *)gump->Add(new CGUIText(0x0386, 20, 16));
        text->CreateTextureA(1, menuName, 370);

        int offsetY = 35 + text->m_Texture.Height;
        int gumpHeight = 70 + offsetY;
        for (int i = 0; i < count; i++)
        {
            const auto &entryName = entries[i].Name;
            gump->Add(new CGUIRadio((int)i + 1, 0x138A, 0x138B, 0x138A, 20, offsetY)); //Button
            offsetY += 2;

            text = (CGUIText *)gump->Add(new CGUIText(0x0386, 50, offsetY));
            text->CreateTextureA(1, entryName, 340);

            int addHeight = text->m_Texture.Height;
            if (addHeight < 21)
            {
                addHeight = 21;
            }

            offsetY += addHeight - 1;
            gumpHeight += addHeight;
        }
        offsetY += 5;

        gump->Add(new CGUIButton(
            CGumpGrayMenu::ID_GGM_CANCEL, 0x1450, 0x1450, 0x1451, 70, offsetY)); //CANCEL
        gump->Add(new CGUIButton(
            CGumpGrayMenu::ID_GGM_CONTINUE, 0x13B2, 0x13B2, 0x13B3, 200, offsetY)); //CONTINUE

        background->Height = gumpHeight;
        g_GumpManager.AddGump(gump);
    }
}

void CPacketManager::AddHTMLGumps(CGump *gump, std::vector<HTMLGumpDataInfo> &list)
{
    for (int i = 0; i < (int)list.size(); i++)
    {
        HTMLGumpDataInfo &data = list[i];

        CGUIHTMLGump *htmlGump = (CGUIHTMLGump *)gump->Add(new CGUIHTMLGump(
            data.TextID + 1,
            0x0BB8,
            data.sGumpCoords->X,
            data.sGumpCoords->Y,
            data.Width,
            data.Height,
            data.HaveBackground != 0,
            data.HaveScrollbar != 0));
        htmlGump->DrawOnly = (data.HaveScrollbar == 0);

        int width = htmlGump->Width;

        if (data.HaveScrollbar != 0)
        {
            width -= 16;
        }

        uint32_t htmlColor = 0xFFFFFFFF;
        uint16_t color = 0;

        if (data.Color != 0)
        {
            if (data.Color == 0x00FFFFFF)
            {
                htmlColor = 0xFFFFFFFE;
            }
            else
            {
                htmlColor = (uo_color16_to_32((uint16_t)data.Color) << 8) | 0xFF;
            }
        }
        else if (data.HaveBackground == 0)
        {
            color = 0xFFFF;

            if (data.HaveScrollbar == 0)
            {
                htmlColor = 0x010101FF;
            }
        }
        else
        {
            width -= 9;
            htmlColor = 0x010101FF;
        }

        CGUIHTMLText *htmlText = (CGUIHTMLText *)htmlGump->Add(new CGUIHTMLText(
            data.TextID,
            (uint8_t)(g_Config.ClientVersion >= CV_305D),
            color,
            0,
            0,
            width,
            TS_LEFT,
            /*UOFONT_BLACK_BORDER*/ 0,
            htmlColor));

        if (data.IsXMF)
        {
            htmlText->Text =
                g_ClilocManager.ParseXmfHtmlArgumentsToCliloc(data.TextID, false, data.Args);
            htmlText->Create(data.HaveBackground == 0);
            htmlGump->CalculateDataSize();
        }
    }

    list.clear();
}

PACKET_HANDLER(OpenGump)
{
    if (g_World == nullptr)
    {
        return;
    }

#if defined(XUO_ASSISTANT)
    xuoassist::g_GumpReceived = true;
    xuoassist::g_GumpManager.RemoveLastGump();
#endif

    std::vector<HTMLGumpDataInfo> htmlGumlList;

    const uint32_t serial = ReadUInt32BE();
    const uint32_t id = ReadUInt32BE();
    int locX = ReadInt32BE();
    int locY = ReadInt32BE();

    // Pre-2.0.0: the 1998 handler (0x462580) always places the gump at the
    // server x/y (its own coords cache only feeds the 0x24 container gumps),
    // so the cached-coords override and the store are modern-only. The
    // trailing text-args block parses the same in both eras.
    if (g_Config.ProtocolClientVersion >= CV_200)
    {
        auto found = m_GumpsCoordsCache.find(id);
        if (found != m_GumpsCoordsCache.end())
        {
            locX = found->second.X;
            locY = found->second.Y;
        }
        else
        {
            SetCachedGumpCoords(id, locX, locY);
        }
    }

    CGumpGeneric *gump = new CGumpGeneric(serial, locX, locY, id);
#if defined(XUO_ASSISTANT)
    xuoassist::g_GumpManager.AddGump(serial, locX, locY, id);
#endif

    uint16_t commandsLength = ReadUInt16BE();
    auto commands = ReadString(commandsLength);

    TextFileParser parser({}, " ", "", "{}");
    TextFileParser cmdParser({}, " ", "", "");
    TextFileParser tilepicGraphicParser({}, ",", "", "");

    auto commandList = parser.GetTokens(commands);
    CBaseGUI *lastGumpObject = nullptr;

    bool EntryChanged = false;
    int FirstPage = 0;
    int CurrentPage = 0;
    CEntryText *ChangeEntry = nullptr;

    for (const astr_t &str : commandList)
    {
        auto list = cmdParser.GetTokens(str, false);
        const int listSize = (int)list.size();
        if (listSize == 0)
        {
            continue;
        }

        auto cmd = str_lower(list[0]);
        CBaseGUI *go = nullptr;
        if (cmd == "nodispose")
        {
#if defined(XUO_ASSISTANT)
            gump->NoDispose = true;
#endif
        }
        else if (cmd == "nomove")
        {
            gump->NoMove = true;
        }
        else if (cmd == "noclose")
        {
            gump->NoClose = true;
        }
        else if (cmd == "page")
        {
            if (listSize >= 2)
            {
                AddHTMLGumps(gump, htmlGumlList);
                const int page = str_to_int(list[1]);
                go = new CGUIPage(page);
                if (FirstPage == 0)
                {
                    FirstPage = page;
                }
                CurrentPage = page;
            }
        }
        else if (cmd == "group")
        {
            if (listSize >= 2)
            {
                const int group = str_to_int(list[1]);
                go = new CGUIGroup(group);
            }
        }
        else if (cmd == "endgroup")
        {
            go = new CGUIGroup(0);
        }
        else if (cmd == "resizepic")
        {
            if (listSize >= 6)
            {
                const int x = str_to_int(list[1]);
                const int y = str_to_int(list[2]);
                const int graphic = str_to_int(list[3]);
                const int width = str_to_int(list[4]);
                const int height = str_to_int(list[5]);
                go = new CGUIResizepic(0, graphic, x, y, width, height);
                go->DrawOnly = true;
            }
        }
        else if (cmd == "checkertrans")
        {
            if (listSize >= 5)
            {
                const int x = str_to_int(list[1]);
                const int y = str_to_int(list[2]);
                const int width = str_to_int(list[3]);
                const int height = str_to_int(list[4]);
                go = new CGUIChecktrans(x, y, width, height);
            }
        }
        else if (cmd == "button")
        {
            if (listSize >= 5)
            {
                const int x = str_to_int(list[1]);
                const int y = str_to_int(list[2]);
                const int up = str_to_int(list[3]);
                const int down = str_to_int(list[4]);
                int action = 0;
                int toPage = 0;
                int index = 0;
                if (listSize >= 6)
                {
                    action = str_to_int(list[5]);
                }
                if (listSize >= 7)
                {
                    toPage = str_to_int(list[6]);
                }
                if (listSize >= 8)
                {
                    index = str_to_int(list[7]);
                }
                if (action != 0)
                {
                    toPage = -1;
                }
                go = new CGUIButton(index, up, up, down, x, y);
                go->BoundingBoxCheck = true;
                ((CGUIButton *)go)->ToPage = toPage;
            }
        }
        else if (cmd == "buttontileart")
        {
            if (listSize >= 12)
            {
                const int x = str_to_int(list[1]);
                const int y = str_to_int(list[2]);
                const int up = str_to_int(list[3]);
                const int down = str_to_int(list[4]);
                const int action = str_to_int(list[5]);
                int toPage = str_to_int(list[6]);
                const int index = str_to_int(list[7]);
                const int tileGraphic = str_to_int(list[8]);
                const int tileColor = str_to_int(list[9]);
                const int tileX = str_to_int(list[10]);
                const int tileY = str_to_int(list[11]);
                if (action != 0)
                {
                    toPage = -1;
                }
                go = new CGUIButtonTileart(
                    index, up, up, down, x, y, tileGraphic, tileColor, tileX, tileY);

                ((CGUIButton *)go)->ToPage = toPage;
            }
        }
        else if (cmd == "checkbox")
        {
            if (listSize >= 5)
            {
                const int x = str_to_int(list[1]);
                const int y = str_to_int(list[2]);
                const int up = str_to_int(list[3]);
                const int down = str_to_int(list[4]);
                int state = 0;
                int index = 0;
                if (listSize >= 6)
                {
                    state = str_to_int(list[5]);
                }
                if (listSize >= 7)
                {
                    index = str_to_int(list[6]);
                }
                go = new CGUICheckbox(index, up, down, up, x, y);
                ((CGUICheckbox *)go)->Checked = (state != 0);
            }
        }
        else if (cmd == "radio")
        {
            if (listSize >= 5)
            {
                const int x = str_to_int(list[1]);
                const int y = str_to_int(list[2]);
                const int up = str_to_int(list[3]);
                const int down = str_to_int(list[4]);
                int state = 0;
                int index = 0;
                if (listSize >= 6)
                {
                    state = str_to_int(list[5]);
                }
                if (listSize >= 7)
                {
                    index = str_to_int(list[6]);
                }
                go = new CGUIRadio(index, up, down, up, x, y);
                ((CGUIRadio *)go)->Checked = (state != 0);
            }
        }
        else if (cmd == "text")
        {
            if (listSize >= 5)
            {
                const int x = str_to_int(list[1]);
                const int y = str_to_int(list[2]);
                int color = str_to_int(list[3]);
                const int index = str_to_int(list[4]);

                if (color != 0)
                {
                    color++;
                }

                go = new CGUIGenericText(index, color, x, y);
                go->DrawOnly = true;
            }
        }
        else if (cmd == "croppedtext")
        {
            if (listSize >= 7)
            {
                const int x = str_to_int(list[1]);
                const int y = str_to_int(list[2]);
                const int width = str_to_int(list[3]);
                const int _height = str_to_int(list[4]);
                (void)_height;
                int color = str_to_int(list[5]);
                const int index = str_to_int(list[6]);

                if (color != 0)
                {
                    color++;
                }

                go = new CGUIGenericText(index, color, x, y, width);
                go->DrawOnly = true;
            }
        }
        else if (cmd == "textentry")
        {
            if (listSize >= 8)
            {
                const int x = str_to_int(list[1]);
                const int y = str_to_int(list[2]);
                const int width = str_to_int(list[3]);
                const int height = str_to_int(list[4]);
                const int color = str_to_int(list[5]);
                const int index = str_to_int(list[6]);
                const int textIndex = str_to_int(list[7]);

                //if (color)
                //	color++;

                gump->Add(new CGUIHitBox(index + 1, x, y, width, height));
                gump->Add(new CGUIScissor(true, x, y, 0, 0, width, height));
                go = new CGUIGenericTextEntry(index + 1, textIndex, color, x, y);
                ((CGUIGenericTextEntry *)go)->CheckOnSerial = true;
                ((CGUITextEntry *)go)->m_Entry.Width = width;
                if (!EntryChanged)
                {
                    if (CurrentPage == 0 || CurrentPage == FirstPage)
                    {
                        ChangeEntry = &((CGUITextEntry *)go)->m_Entry;
                        EntryChanged = true;
                    }
                }
            }
        }
        else if (cmd == "textentrylimited")
        {
            if (listSize >= 9)
            {
                const int x = str_to_int(list[1]);
                const int y = str_to_int(list[2]);
                const int width = str_to_int(list[3]);
                const int height = str_to_int(list[4]);
                const int color = str_to_int(list[5]);
                const int index = str_to_int(list[6]);
                const int textIndex = str_to_int(list[7]);
                const int length = str_to_int(list[8]);

                //if (color)
                //	color++;

                gump->Add(new CGUIHitBox(index + 1, x, y, width, height));
                gump->Add(new CGUIScissor(true, x, y, 0, 0, width, height));
                go = new CGUIGenericTextEntry(index + 1, textIndex, color, x, y, 0, length);
                ((CGUIGenericTextEntry *)go)->CheckOnSerial = true;
                ((CGUITextEntry *)go)->m_Entry.Width = width;
                if (!EntryChanged)
                {
                    if (CurrentPage == 0 || CurrentPage == FirstPage)
                    {
                        ChangeEntry = &((CGUITextEntry *)go)->m_Entry;
                        EntryChanged = true;
                    }
                }
            }
        }
        else if (cmd == "tilepic" || cmd == "tilepichue")
        {
            if (listSize >= 4)
            {
                const int x = str_to_int(list[1]);
                const int y = str_to_int(list[2]);
                int color = 0;
                int graphic = 0;
                if (cmd == "tilepic")
                {
                    auto graphicList = tilepicGraphicParser.GetTokens(list[3]);
                    if (!graphicList.empty())
                    {
                        graphic = str_to_int(graphicList[0]);
                        if (graphicList.size() >= 2)
                        {
                            color = str_to_int(graphicList[1]);
                        }
                    }
                }
                else
                {
                    graphic = str_to_int(list[3]);
                }

                if (listSize >= 5)
                {
                    color = str_to_int(list[4]);
                }
                if (color != 0)
                {
                    gump->Add(new CGUIShader(&g_ColorizerShader, true));
                }
                go = new CGUITilepic(graphic, color, x, y);
                go->DrawOnly = true;
            }
        }
        else if (cmd == "gumppic")
        {
            if (listSize >= 4)
            {
                const int x = str_to_int(list[1]);
                const int y = str_to_int(list[2]);
                const int graphic = str_to_int(list[3]);
                int color = 0;
                if (listSize >= 5 && g_Config.ClientVersion >= CV_305D)
                {
                    TextFileParser gumppicParser({}, "=", "", "");
                    auto hueList = gumppicParser.GetTokens(list[4]);
                    if (hueList.size() > 1)
                    {
                        color = str_to_int(hueList[1]);
                    }
                    else
                    {
                        color = str_to_int(hueList[0]);
                    }

                    if (listSize >= 6)
                    {
                        auto classList = gumppicParser.GetTokens(list[5]);
                        if (hueList.size() > 1)
                        {
                            if (str_lower(classList[0]) == "class" &&
                                str_lower(str_trim(classList[1])) == "virtuegumpitem")
                            {
                                go = new CGUIVirtueGump(graphic, x, y);
                            }
                        }
                    }
                }

                if (go == nullptr)
                {
                    if (color != 0)
                    {
                        gump->Add(new CGUIShader(&g_ColorizerShader, true));
                    }
                    go = new CGUIGumppic(graphic, x, y);
                    go->Color =
                        color; // server hue 0 = uncolored; SendColorsToShader indexes hues 1-based (color - 1)
                    go->DrawOnly = true;
                }
            }
        }
        else if (cmd == "gumppictiled")
        {
            if (listSize >= 6)
            {
                const int x = str_to_int(list[1]);
                const int y = str_to_int(list[2]);
                const int width = str_to_int(list[3]);
                const int height = str_to_int(list[4]);
                const int graphic = str_to_int(list[5]);
                if (width > 0 && height > 0)
                {
                    go = new CGUIGumppicTiled(graphic, x, y, width, height);
                    go->DrawOnly = true;
                }
            }
        }
        else if (cmd == "htmlgump" || cmd == "xmfhtmlgump" || cmd == "xmfhtmlgumpcolor")
        {
            if (listSize >= 8)
            {
                HTMLGumpDataInfo htmlInfo = {};
                htmlInfo.IsXMF = (cmd != "htmlgump");
                GumpCoords *gumpCoords = new GumpCoords{ str_to_int(list[1]), str_to_int(list[2]) };
                htmlInfo.sGumpCoords = gumpCoords;
                htmlInfo.Width = str_to_int(list[3]);
                htmlInfo.Height = str_to_int(list[4]);
                htmlInfo.TextID = str_to_int(list[5]);
                htmlInfo.HaveBackground = str_to_int(list[6]);
                htmlInfo.HaveScrollbar = str_to_int(list[7]);
                htmlInfo.Color = 0;
                if (cmd == "xmfhtmlgumpcolor" && listSize >= 9)
                {
                    htmlInfo.Color = str_to_int(list[8]);
                    if (htmlInfo.Color == 0x7FFF)
                    {
                        htmlInfo.Color = 0x00FFFFFF;
                    }
                }
                htmlGumlList.push_back(htmlInfo);
            }
        }
        else if (cmd == "xmfhtmltok")
        {
            if (listSize >= 9)
            {
                HTMLGumpDataInfo htmlInfo = {};
                htmlInfo.IsXMF = true;
                GumpCoords *gumpCoords = new GumpCoords{ str_to_int(list[1]), str_to_int(list[2]) };
                htmlInfo.sGumpCoords = gumpCoords;
                htmlInfo.Width = str_to_int(list[3]);
                htmlInfo.Height = str_to_int(list[4]);
                htmlInfo.HaveBackground = str_to_int(list[5]);
                htmlInfo.HaveScrollbar = str_to_int(list[6]);
                htmlInfo.Color = str_to_int(list[7]);
                if (htmlInfo.Color == 0x7FFF)
                {
                    htmlInfo.Color = 0x00FFFFFF;
                }
                htmlInfo.TextID = str_to_int(list[8]);
                htmlInfo.Args = wstr_from(list[9]);
                if (listSize >= 10)
                {
                }
                htmlGumlList.push_back(htmlInfo);
            }
        }
        else if (cmd == "tooltip")
        {
            if (listSize >= 2 && lastGumpObject != nullptr)
            {
                lastGumpObject->ClilocID = str_to_int(list[1]);
            }
        }
        else if (cmd == "mastergump")
        {
            if (listSize >= 2)
            {
                gump->MasterGump = str_to_int(list[1]);
            }
        }

#if defined(XUO_ASSISTANT)
        xuoassist::g_GumpManager.SetLastGumpType(cmd, str);
#endif

        if (go != nullptr)
        {
            lastGumpObject = go;
            gump->Add(go);
            if ((go->Type == GOT_TILEPIC || go->Type == GOT_GUMPPIC) && (go->Color != 0u))
            {
                gump->Add(new CGUIShader(&g_ColorizerShader, false));
            }
            else if (go->Type == GOT_TEXTENTRY)
            {
                gump->Add(new CGUIScissor(false));
            }
        }
    }

    AddHTMLGumps(gump, htmlGumlList);
    const int textLinesCount = ReadInt16BE();
    for (int i = 0; i < textLinesCount; i++)
    {
        const int linelen = ReadInt16BE();
        wstr_t line;
        if (linelen > 0)
        {
            line = ReadWStringBE(linelen);
        }
        gump->AddText(i, line);
#if defined(XUO_ASSISTANT)
        xuoassist::g_GumpManager.SetLastGumpText(line);
#endif
    }

#if defined(XUO_ASSISTANT)
    if (xuoassist::g_GumpManager.Consume())
    {
        // the client gump exists only to feed the assistant record while
        // parsing; a consumed gump is answered without being shown, so drop it
        delete gump;
        return;
    }
#endif

    if (EntryChanged)
    {
        g_EntryPointer = ChangeEntry;
    }
    g_GumpManager.AddGump(gump);
}

PACKET_HANDLER(OpenCompressedGump)
{
    if (g_World == nullptr)
    {
        return;
    }

    uint32_t senderID = ReadUInt32BE();
    uint32_t gumpID = ReadUInt32BE();
    uint32_t x = ReadUInt32BE();
    uint32_t y = ReadUInt32BE();
    uLongf cLen = ReadUInt32BE() - 4; //Compressed Length (4 == sizeof(DecompressedLen)
    uLongf dLen = ReadUInt32BE();     //Decompressed Length

    if (cLen < 1)
    {
        Info(Network, "CLen=%lu - server sent bad compressed gump data", cLen);
        return;
    }
    if ((int)(28 + cLen) > Size)
    {
        Info(Network, "server sent bad compressed gump data");
        return;
    }

    // Layout data.....
    std::vector<uint8_t> decLayoutData(dLen);
    Info(
        Network,
        "gump layout:\n\tSenderID=0x%08X\n\tGumpID=0x%08X\n\tCLen=%lu\n\tDLen=%lu\nDecompressing layout gump data...",
        senderID,
        gumpID,
        cLen,
        dLen);

    int z_err = uncompress(&decLayoutData[0], &dLen, Ptr, cLen);
    if (z_err != Z_OK)
    {
        Info(Network, "layout gump decompression error %d", z_err);
        return;
    }

    TRACE(Network, "layout gump data decompressed");
    Move(cLen);

    uint32_t linesCount = ReadUInt32BE(); //Text lines count
    uint32_t cTLen = 0;
    uLongf dTLen = 0;
    std::vector<uint8_t> gumpDecText;

    if (linesCount > 0)
    {
        cTLen = ReadUInt32BE(); //Compressed lines length
        dTLen = ReadUInt32BE(); //Decompressed lines length

        gumpDecText.resize(dTLen);
        TRACE(Network, "decompressing text gump data");

        z_err = uncompress(&gumpDecText[0], &dTLen, Ptr, cTLen);
        if (z_err != Z_OK)
        {
            Info(Network, "text gump decompression error %d", z_err);
            return;
        }

        TRACE(Network, "text gump data decompressed");
        TRACE(Network, "gump text lines:");
        TRACE(Network, "\tlinesCount=%d, cTLen=%d, dTLen=%lu", linesCount, cTLen, dTLen);
    }

    int newsize = 21 + dLen + 2 + dTLen;

    std::vector<uint8_t> newbufData(newsize);
    uint8_t *newbuf = &newbufData[0];
    newbuf[0] = 0xb0;
    pack16(newbuf + 1, newsize);
    pack32(newbuf + 3, senderID);
    pack32(newbuf + 7, gumpID);
    pack32(newbuf + 11, x);
    pack32(newbuf + 15, y);
    pack16(newbuf + 19, (uint16_t)dLen);
    memcpy(newbuf + 21, &decLayoutData[0], dLen);
    pack16(newbuf + 21 + dLen, (uint16_t)linesCount);

    if (linesCount > 0)
    {
        memcpy(newbuf + 23 + dLen, &gumpDecText[0], dTLen);
    }
    else
    {
        newbuf[newsize - 1] = 0x00;
    }

    TRACE(Network, "gump decompressed. newsize=%d", newsize);
    Size = newsize;
    Start = newbuf;
    End = Start + Size;
    OnPacket();
}

PACKET_HANDLER(DyeData)
{
    uint32_t serial = ReadUInt32BE();
    Move(2);
    uint16_t graphic = ReadUInt16BE();

    OpenDyeGump(serial, graphic);
}

// The dye-gump open core of the 0x95 DyeData handler; also the direct entry
// point for the assistant's font-color picker (the former injected 0x95 copy).
void CPacketManager::OpenDyeGump(uint32_t serial, uint16_t graphic)
{
    CSize gumpSize = g_Game.GetGumpDimension(0x0906);

    auto x = int16_t((g_GameWindow.GetSize().Width / 2) - (gumpSize.Width / 2));
    auto y = int16_t((g_GameWindow.GetSize().Height / 2) - (gumpSize.Height / 2));
    CGumpDye *gump = new CGumpDye(serial, x, y, graphic);

    g_GumpManager.AddGump(gump);
}

PACKET_HANDLER(DisplayMap)
{
    if (g_World == nullptr)
    {
        return;
    }

    uint32_t serial = ReadUInt32BE();
    uint16_t gumpid = ReadUInt16BE();

    // Pre-2.0.0 guards (0x459200): the map gump only opens for a map graphic
    // (gumpid > 0x139C) on an object that resolves — the 1998 handler calls a
    // virtual on the lookup result unchecked, crossuo skips instead (the
    // item-class virtual there folds into the existence check).
    if (g_Config.ProtocolClientVersion < CV_200 &&
        (gumpid <= 0x139C || g_World->FindWorldItem(serial) == nullptr))
    {
        return;
    }

    TRACE(Network, "gumpid = 0x%04X", gumpid);

    uint16_t startX = ReadUInt16BE();
    uint16_t startY = ReadUInt16BE();
#if defined(XUO_ASSISTANT)
    // the mapecho feature keys its 0x56 "map opened to" coordinates off the
    // last opened map's start corner (the 0xF5 facet variant is excluded);
    // the hook assigns the same parsed fields
    if (xuoassist::EnabledFeatureMapEcho() && *Start != 0xF5)
    {
        xuoassist::g_LastTMapX = startX;
        xuoassist::g_LastTMapY = startY;
    }
#endif
    uint16_t endX = ReadUInt16BE();
    uint16_t endY = ReadUInt16BE();
    uint16_t width = ReadUInt16BE();
    uint16_t height = ReadUInt16BE();

    CGumpMap *gump = new CGumpMap(serial, gumpid, startX, startY, endX, endY, width, height);

    // the legacy 0x90 packet gives no facet; assume the chart belongs to the
    // facet the player currently occupies (0xF5 overrides it below)
    gump->Facet = (g_Player != nullptr ? g_Player->MapIndex : 0);

    if (*Start == 0xF5 || g_Config.ProtocolClientVersion >= CV_308Z) // 308z or higher?
    {
        uint16_t facet = 0;

        if (*Start == 0xF5)
        {
            facet = ReadUInt16BE();
            gump->Facet = facet;
        }

        g_MultiMap.LoadFacet(gump, gump->m_Texture, facet);
    }
    else
    {
        g_MultiMap.LoadMap(gump, gump->m_Texture);
    }

    TRACE(Network, "GumpX=%d GumpY=%d", startX, startY);
    TRACE(Network, "GumpTX=%d GumpTY=%d", endX, endY);
    TRACE(Network, "GumpW=%d GumpH=%d", width, height);

    g_GumpManager.AddGump(gump);

    CGameItem *obj = g_World->FindWorldItem(serial);

    if (obj != nullptr)
    {
        obj->Opened = true;
    }
}

PACKET_HANDLER(MapData)
{
    if (g_World == nullptr)
    {
        return;
    }

    uint32_t serial = ReadUInt32BE();
    CGumpMap *gump = (CGumpMap *)g_GumpManager.UpdateGump(serial, 0, GT_MAP);

    if (gump != nullptr && gump->m_DataBox != nullptr)
    {
        const MAP_MESSAGE action = (MAP_MESSAGE)ReadUInt8();
        const uint8_t pin_or_mode = ReadUInt8();
        const uint16_t x = ReadUInt16BE();
        const uint16_t y = ReadUInt16BE();
        switch (action)
        {
            case MM_ADD: //Add Pin
            {
                gump->m_DataBox->Add(new CGUIGumppic(0x139B, x, y));
                gump->WantRedraw = true;
#if defined(XUO_ASSISTANT)
                // the echo/tracker hooks run whenever the data arrives, with no gump-open check of their own
                if (xuoassist::EnabledFeatureMapEcho() && pin_or_mode == 0)
                {
                    xuoassist::g_AssistantEvents->OnMapData(x, y);
                }
#endif
                break;
            }
            case MM_INSERT: //Insert New Pin
            {
                break;
            }
            case MM_MOVE: //Change Pin
            {
                break;
            }
            case MM_REMOVE: //Remove Pin
            {
                break;
            }
            case MM_CLEAR: //Clear Pins
            {
                gump->m_DataBox->Clear();
                gump->WantRedraw = true;

                break;
            }
            case MM_EDIT: //Edit Pins
            {
                break;
            }
            case MM_EDIT_RESPONSE: //Reply From Server to Action 6 (Plotting request)
            {
                gump->SetPlotState(pin_or_mode);

                break;
            }
            default:
                break;
        }
    }
}

PACKET_HANDLER(TipWindow)
{
    uint8_t flag = ReadUInt8();

    if (flag != 1) //1 - ignore
    {
        uint32_t serial = ReadUInt32BE();
        short len = ReadInt16BE();

        auto str = ReadString(len);

        int x = 20;
        int y = 20;

        if (flag == 0u)
        {
            x = 200;
            y = 100;
        }

        CGumpTip *gump = new CGumpTip(serial, x, y, str, flag != 0);

        g_GumpManager.AddGump(gump);
    }
}

PACKET_HANDLER(CharacterProfile)
{
    if (g_World == nullptr)
    {
        return;
    }

    uint32_t serial = ReadUInt32BE();
    auto topText = wstr_from(ReadString());
    auto bottomText = ReadWStringBE();
    auto dataText = ReadWStringBE();
#if defined(XUO_ASSISTANT)
    // profile store + the one-shot BlockProfile consume: the flag resets on
    // the first profile arrival and that profile's gump is kept from the
    // client
    CGameCharacter *obj = g_World->FindWorldCharacter(serial);
    if (obj != nullptr)
    {
        obj->ProfileReceived = true;
        obj->Profile = str_from(topText) + "\n" + str_from(dataText) + "\n" + str_from(bottomText);
        if (obj->BlockProfile)
        {
            obj->BlockProfile = false;
            return;
        }
    }
#endif
    CGumpProfile *gump = new CGumpProfile(serial, 170, 90, topText, bottomText, dataText);
    g_GumpManager.AddGump(gump);
}

PACKET_HANDLER(BulletinBoardData)
{
    if (g_World == nullptr)
    {
        return;
    }

    switch (ReadUInt8())
    {
        case 0: //Open board
        {
            uint32_t serial = ReadUInt32BE();

            CGameItem *item = g_World->FindWorldItem(serial);

            if (item != nullptr)
            {
                CGumpBulletinBoard *bbGump =
                    (CGumpBulletinBoard *)g_GumpManager.UpdateGump(serial, 0, GT_BULLETIN_BOARD);

                if (bbGump != nullptr)
                {
                    CBaseGUI *bbItem = (CBaseGUI *)bbGump->m_HTMLGump->m_Items;

                    while (bbItem != nullptr)
                    {
                        CBaseGUI *bbNext = (CBaseGUI *)bbItem->m_Next;

                        if (bbItem->Type == GOT_BB_OBJECT)
                        {
                            bbGump->m_HTMLGump->Delete(bbItem);
                        }

                        bbItem = bbNext;
                    }

                    bbGump->m_HTMLGump->CalculateDataSize();
                }

                item->Opened = true;
            }

            astr_t str((char *)Ptr);

            int x = (g_GameWindow.GetSize().Width / 2) - 245;
            int y = (g_GameWindow.GetSize().Height / 2) - 205;

            CGumpBulletinBoard *gump = new CGumpBulletinBoard(serial, x, y, str);

            g_GumpManager.AddGump(gump);

            break;
        }
        case 1: //Summary message
        {
            uint32_t boardSerial = ReadUInt32BE();

            CGumpBulletinBoard *gump =
                (CGumpBulletinBoard *)g_GumpManager.GetGump(boardSerial, 0, GT_BULLETIN_BOARD);

            if (gump != nullptr)
            {
                uint32_t serial = ReadUInt32BE();
                const uint32_t _parentID = ReadUInt32BE();
                (void)_parentID;

                //poster
                int len = ReadUInt8();
                auto text = (len > 0 ? wstr_from_utf8(ReadString(len)) : L"") + L" - ";

                //subject
                len = ReadUInt8();
                text += (len > 0 ? wstr_from_utf8(ReadString(len)) : L"") + L" - ";

                //data time
                len = ReadUInt8();
                text += (len > 0 ? wstr_from_utf8(ReadString(len)) : L"");

                int posY = (gump->m_HTMLGump->GetItemsCount() - 5) * 18;

                if (posY < 0)
                {
                    posY = 0;
                }

                gump->m_HTMLGump->Add(new CGUIBulletinBoardObject(serial, 0, posY, text));
                gump->m_HTMLGump->CalculateDataSize();
            }

            break;
        }
        case 2: //Message
        {
            uint32_t boardSerial = ReadUInt32BE();

            CGumpBulletinBoard *gump =
                (CGumpBulletinBoard *)g_GumpManager.GetGump(boardSerial, 0, GT_BULLETIN_BOARD);

            if (gump != nullptr)
            {
                uint32_t serial = ReadUInt32BE();

                //poster
                int len = ReadUInt8();
                auto poster = (len > 0 ? wstr_from_utf8(ReadString(len)) : L"");

                //subject
                len = ReadUInt8();
                auto subject = (len > 0 ? wstr_from_utf8(ReadString(len)) : L"");

                //data time
                len = ReadUInt8();
                auto dataTime = (len > 0 ? wstr_from_utf8(ReadString(len)) : L"");

                //unused, in old clients: user's graphic, color
                Move(4);

                uint8_t unknown = ReadUInt8();

                if (unknown > 0)
                {
                    //unused data
                    Move(unknown * 4);
                }

                uint8_t lines = ReadUInt8();
                wstr_t data;

                for (int i = 0; i < lines; i++)
                {
                    uint8_t linelen = ReadUInt8();

                    if (data.length() != 0u)
                    {
                        data += L"\n";
                    }

                    if (linelen > 0)
                    {
                        data += wstr_from_utf8(ReadString(linelen));
                    }
                }

                uint8_t variant = 1 + (int)(poster == wstr_from(g_Player->GetName()));
                g_GumpManager.AddGump(new CGumpBulletinBoardItem(
                    serial, 0, 0, variant, boardSerial, poster, subject, dataTime, data));
            }

            break;
        }
        default:
            break;
    }
}

PACKET_HANDLER(OpenBook) // 0x93
{
    if (g_World == nullptr)
    {
        return;
    }

    uint32_t serial = ReadUInt32BE();
    uint8_t flags = ReadUInt8();
    auto pageCount = ReadUInt16BE();

    CGumpBook *gump = new CGumpBook(
        serial, 0, 0, pageCount, flags != 0, (g_Config.ProtocolClientVersion >= CV_308Z));
    gump->m_EntryTitle->m_Entry.SetTextA(ReadString(60));
    gump->m_EntryAuthor->m_Entry.SetTextA(ReadString(30));
    g_GumpManager.AddGump(gump);
}

PACKET_HANDLER(OpenBookNew) // 0xD4
{
    if (g_World == nullptr)
    {
        return;
    }

    uint32_t serial = ReadUInt32BE();
    uint8_t flag1 = ReadUInt8();
    uint8_t flag2 = ReadUInt8();
    uint16_t pageCount = ReadUInt16BE();

    CGumpBook *gump = new CGumpBook(serial, 0, 0, pageCount, (flag1 + flag2) != 0, true);
    int titleLen = ReadUInt16BE();
    if (titleLen > 0)
    {
        gump->m_EntryTitle->m_Entry.SetTextA(ReadString(titleLen));
    }

    int authorLen = ReadUInt16BE();
    if (authorLen > 0)
    {
        gump->m_EntryAuthor->m_Entry.SetTextA(ReadString(authorLen));
    }
    g_GumpManager.AddGump(gump);
}

PACKET_HANDLER(BookData)
{
    if (g_World == nullptr)
    {
        return;
    }

    uint32_t serial = ReadUInt32BE();

    CGumpBook *gump = (CGumpBook *)g_GumpManager.GetGump(serial, 0, GT_BOOK);

    if (gump != nullptr)
    {
        uint16_t pageCount = ReadUInt16BE();

        for (int i = 0; i < pageCount && !IsEOF(); i++)
        {
            // An entry is page u16 + line count u16; a well-formed frame
            // carries every entry its page count lists, so a short remainder
            // means the frame is malformed and the walk stops here rather
            // than pulling zeroed pages from past the frame end.
            if (Size - Pos() < 4)
            {
                break;
            }

            uint16_t page = ReadUInt16BE();

            if (page > gump->PageCount)
            {
                continue;
            }

            uint16_t lineCount = ReadUInt16BE();

            // A book page holds at most 20 lines; the field is u16, so a
            // larger count is malformed input. The clamp keeps the line walk
            // on the page the entry describes instead of letting it run for
            // 65k lines off the end of the frame.
            if (lineCount > 20)
            {
                lineCount = 20;
            }

            wstr_t str;

            for (int j = 0; j < lineCount && !IsEOF(); j++)
            {
                if (j != 0)
                {
                    str += L'\n';
                }

                auto temp = wstr_from_utf8(ReadString());

                while ((temp.length() != 0u) && (temp.back() == L'\n' || temp.back() == L'\r'))
                {
                    temp.resize(temp.length() - 1);
                }

                str += temp;
            }

            gump->SetPageData(page, str);
        }
    }
}

PACKET_HANDLER(BuyList)
{
#if defined(XUO_ASSISTANT)
    // wait-flag for scripts/macros waiting on the shop gump; set before any
    // parse (the price/name bookkeeping itself already
    // lives in this handler)
    xuoassist::g_ShopReceived = true;
#endif
    // Pre-2.0.0: the 1998 client (0x45dda0) rebuilds its vendor item list from
    // this packet, but crossuo's parse targets the modern wire and there is no
    // legacy shop UI behind it, so the packet is dropped
    if (g_Config.ProtocolClientVersion < CV_200)
    {
        Warning(Network, "0x74 vendor buy list ignored (pre-2.0 protocol)");
        return;
    }

    if (g_World == nullptr)
    {
        return;
    }

    uint32_t serial = ReadUInt32BE();

    CGameItem *container = g_World->FindWorldItem(serial);

    if (container == nullptr)
    {
        Error(Network, "buy container not found");
        return;
    }

    uint32_t vendorSerial = container->Container;

#if defined(XUO_ASSISTANT)
    // the shop agent matches its pending actions by vendor serial; 0x74 is
    // parsed before the 0x24 open-container event fires OnOpenContainer
    xuoassist::g_ShopAgent.SetVendorSerial(vendorSerial);
#endif

    CGameCharacter *vendor = g_World->FindWorldCharacter(vendorSerial);

    if (vendor == nullptr)
    {
        Error(Network, "buy vendor not found");
        return;
    }

    CGumpShop *gump = (CGumpShop *)g_GumpManager.GetGump(vendorSerial, 0, GT_SHOP);

    if (gump != nullptr && (gump->Serial != vendorSerial || !gump->IsBuyGump))
    {
        g_GumpManager.RemoveGump(gump);
        gump = nullptr;
    }

    if (gump == nullptr)
    {
        gump = new CGumpShop(vendorSerial, true, 150, 5);
        g_GumpManager.AddGump(gump);
    }

    gump->WantRedraw = true;

    if (container->Layer == OL_BUY_RESTOCK || container->Layer == OL_BUY)
    {
        uint8_t count = ReadUInt8();

        CGameItem *item = (CGameItem *)container->m_Items;
        //oldp spams this packet twice in a row on NPC verndors. nullptr check is needed t
        if (item == nullptr)
        {
            return;
        }

        // The vendor map lists its entries in X order: walk a sorted copy of
        // the linked list so prices land on the right items
        const bool sortByX = (container->Graphic == 0x2AF8);
        std::vector<CGameItem *> order;
        bool reverse = false;
        if (sortByX)
        {
            for (CGameItem *it = item; it != nullptr; it = (CGameItem *)it->m_Next)
            {
                order.push_back(it);
            }
            std::sort(
                order.begin(),
                order.end(),
                [](CGameItem *a, CGameItem *b) { return a->GetX() < b->GetX(); });
        }
        else
        {
            //skip to last item and read in reverse later
            reverse = true;
            while (item != nullptr && item->m_Next != nullptr)
            {
                item = (CGameItem *)item->m_Next;
            }
        }

        size_t orderIndex = 0;

        CGUIHTMLGump *htmlGump = gump->m_ItemList[0];

        for (int i = 0; i < count; i++)
        {
            if (sortByX)
            {
                if (orderIndex >= order.size())
                {
                    Error(Network, "buy item not found");
                    break;
                }
                item = order[orderIndex++];
            }
            else if (item == nullptr)
            {
                Error(Network, "buy item not found");
                break;
            }

            item->Price = ReadUInt32BE();

            uint8_t nameLen = ReadUInt8();
            auto name = ReadString(nameLen);

            //try int.parse and read cliloc, formatted with the item's tile
            //display name and stack amount (e.g. "bandage: 50")
            int clilocNum = 0;

            if (Int32TryParse(name, clilocNum))
            {
                const astr_t tileName = g_Data.m_Static[item->Graphic].Name;
                const astr_t args = "\t" + tileName + ": \t" + str_from((int)item->Count);
                const wstr_t displayName =
                    g_ClilocManager.ParseArgumentsToClilocString(clilocNum, true, wstr_from(args));
                item->SetName(str_from(displayName));
                item->NameFromCliloc = true;
            }
            else
            {
                item->SetName(name);
                item->NameFromCliloc = false;
            }

            if (!sortByX)
            {
                if (reverse)
                {
                    item = (CGameItem *)item->m_Prev;
                }
                else
                {
                    item = (CGameItem *)item->m_Next;
                }
            }
        }

        htmlGump->CalculateDataSize();
    }
    else
    {
        Warning(Network, "unknown layer for buy container");
    }
}

PACKET_HANDLER(SellList)
{
    if (g_World == nullptr)
    {
        return;
    }

#if defined(XUO_ASSISTANT)
    // wait-flag for scripts/macros waiting on the shop gump
    xuoassist::g_ShopReceived = true;
#endif

    uint32_t serial = ReadUInt32BE();
    CGameCharacter *vendor = g_World->FindWorldCharacter(serial);
    uint16_t itemsCount = ReadUInt16BE();

    // the entries are parsed once; the sell gump below and the shop agent
    // snapshot both consume the parsed list
    struct SellEntry
    {
        uint32_t Serial;
        uint16_t Graphic;
        uint16_t Color;
        uint16_t Count;
        uint16_t Price;
        astr_t Name;
        bool NameFromCliloc;
    };
    std::vector<SellEntry> entries;

    for (int i = 0; i < itemsCount; i++)
    {
        uint32_t itemSerial = ReadUInt32BE();
        uint16_t graphic = ReadUInt16BE();
        uint16_t color = ReadUInt16BE();
        uint16_t count = ReadUInt16BE();
        uint16_t price = ReadUInt16BE();
        int nameLen = ReadInt16BE();
        auto name = ReadString(nameLen);

        int clilocNum = 0;
        bool nameFromCliloc = false;

        if (Int32TryParse(name, clilocNum))
        {
            name = g_ClilocManager.Cliloc(g_Language)->GetA(clilocNum, true);
            nameFromCliloc = true;
        }

        entries.push_back({ itemSerial, graphic, color, count, price, name, nameFromCliloc });
    }

#if defined(XUO_ASSISTANT)
    // send items to the agent, if it consumes we skip the handling on client side
    std::vector<xuoassist::CVendorShopItem> vendorItems;
    for (const SellEntry &entry : entries)
    {
        xuoassist::CVendorShopItem vendorItem;
        vendorItem.Serial = entry.Serial;
        vendorItem.Graphic = entry.Graphic;
        vendorItem.Color = entry.Color;
        vendorItem.Count = entry.Count;
        vendorItem.Price = entry.Price;
        vendorItem.Name = entry.Name;
        vendorItem.NameFromCliloc = entry.NameFromCliloc;
        vendorItems.push_back(vendorItem);
    }
    if (!xuoassist::g_ShopAgent.OnSellList(serial, vendor, vendorItems))
    {
        return;
    }
#endif

    if (vendor == nullptr)
    {
        Error(Network, "sell vendor not found");
        return;
    }

    if (itemsCount == 0u)
    {
        Error(Network, "sell list is empty");
        return;
    }

    g_GumpManager.CloseGump(0, 0, GT_SHOP);

    CGumpShop *gump = new CGumpShop(serial, false, 100, 0);
    CGUIHTMLGump *htmlGump = gump->m_ItemList[0];
    int currentY = 0;
    for (int i = 0; i < (int)entries.size(); i++)
    {
        const SellEntry &entry = entries[i];
        CGUIShopItem *shopItem = (CGUIShopItem *)htmlGump->Add(new CGUIShopItem(
            entry.Serial,
            entry.Graphic,
            entry.Color,
            entry.Count,
            entry.Price,
            entry.Name,
            0,
            currentY));
        shopItem->NameFromCliloc = entry.NameFromCliloc;

        if (i == 0)
        {
            shopItem->Selected = true;
            shopItem->CreateNameText();
            shopItem->UpdateOffsets();
        }

        currentY += shopItem->GetSize().Height;
    }

    htmlGump->CalculateDataSize();

    g_GumpManager.AddGump(gump);
}

PACKET_HANDLER(BuyReply)
{
    // Pre-2.0.0: the 1998 handler (0x45b390) resets/closes its shop gumps on
    // this packet; with 0x74 dropped above no shop gump exists on the legacy
    // flow, so the packet is dropped too
    if (g_Config.ProtocolClientVersion < CV_200)
    {
        Warning(Network, "0x3B vendor buy reply ignored (pre-2.0 protocol)");
        return;
    }

    uint32_t serial = ReadUInt32BE();
    uint8_t flag = ReadUInt8();

    if (flag == 0u)
    { //Close shop gump
        g_GumpManager.CloseGump(serial, 0, GT_SHOP);
    }
}

PACKET_HANDLER(Logout)
{
    g_Game.LogOut();
}

PACKET_HANDLER(OPLInfo)
{
    if (g_TooltipsEnabled)
    {
        uint32_t serial = ReadUInt32BE();
        uint32_t revision = ReadUInt32BE();

        if (!g_ObjectPropertiesManager.RevisionCheck(serial, revision))
        {
            AddMegaClilocRequest(serial);
        }
    }
}

PACKET_HANDLER(CustomHouse)
{
    const bool _compressed = ReadUInt8() == 0x03;
    (void)_compressed;
    bool enableResponse = ReadUInt8() == 0x01;
    uint32_t serial = ReadUInt32BE();
    uint32_t revision = ReadUInt32BE();
    CGameItem *foundationItem = g_World->FindWorldItem(serial);

    if (foundationItem == nullptr)
    {
        return;
    }

    CMulti *multi = foundationItem->GetMulti();

    if (multi == nullptr)
    {
        return;
    }

    ReadUInt16BE();
    ReadUInt16BE();

    CCustomHouse *house = g_CustomHousesManager.Get(serial);

    if (house == nullptr)
    {
        house = new CCustomHouse(serial, revision);
        g_CustomHousesManager.Add(house);
    }
    else
    {
        house->Revision = revision;
    }

    Info(Network, "house updated in cache: 0x%08X 0x%08X", serial, revision);

    house->m_Items.clear();

    short minX = multi->MinX;
    short minY = multi->MinY;
    short maxY = multi->MaxY;

    uint8_t planes = ReadUInt8();

    for (int plane = 0; plane < planes; plane++)
    {
        uint32_t header = ReadUInt32BE();
        uLongf dLen = ((header & 0xFF0000) >> 16) | ((header & 0xF0) << 4);
        int cLen = ((header & 0xFF00) >> 8) | ((header & 0x0F) << 8);
        int planeZ = (header & 0x0F000000) >> 24;
        int planeMode = (header & 0xF0000000) >> 28;

        if (cLen <= 0)
        {
            continue;
        }

        std::vector<uint8_t> decompressedBytes(dLen);
        int z_err = uncompress(&decompressedBytes[0], &dLen, Ptr, cLen);
        if (z_err != Z_OK)
        {
            Info(
                Network,
                "bad CustomHouseStruct compressed data received from server, house serial:%i",
                serial);
            continue;
        }

        CDataReader tempReader(static_cast<uint8_t *>(&decompressedBytes[0]), dLen);
        Move(cLen);

        uint16_t id = 0;
        char x = 0;
        char y = 0;
        char z = 0;

        switch (planeMode)
        {
            case 0:
            {
                for (uint32_t i = 0; i < decompressedBytes.size() / 5; i++)
                {
                    id = tempReader.ReadUInt16BE();
                    x = tempReader.ReadUInt8();
                    y = tempReader.ReadUInt8();
                    z = tempReader.ReadUInt8();

                    if (id != 0)
                    {
                        house->m_Items.push_back(CBuildObject(id, x, y, z));
                    }
                }

                break;
            }
            case 1:
            {
                if (planeZ > 0)
                {
                    z = ((planeZ - 1) % 4) * 20 + 7; // Z=7,27,47,67
                }
                else
                {
                    z = 0;
                }

                for (uint32_t i = 0; i < decompressedBytes.size() / 4; i++)
                {
                    id = tempReader.ReadUInt16BE();
                    x = tempReader.ReadUInt8();
                    y = tempReader.ReadUInt8();

                    if (id != 0)
                    {
                        house->m_Items.push_back(CBuildObject(id, x, y, z));
                    }
                }

                break;
            }
            case 2:
            {
                short xOffs = 0;
                short yOffs = 0;
                short multiHeight = 0;

                if (planeZ > 0)
                {
                    z = ((planeZ - 1) % 4) * 20 + 7; // Z=7,27,47,67
                }
                else
                {
                    z = 0;
                }

                if (planeZ <= 0)
                {
                    xOffs = minX;
                    yOffs = minY;
                    multiHeight = (maxY - minY) + 2;
                }
                else if (planeZ <= 4)
                {
                    xOffs = minX + 1;
                    yOffs = minY + 1;
                    multiHeight = (maxY - minY);
                }
                else
                {
                    xOffs = minX;
                    yOffs = minY;
                    multiHeight = (maxY - minY) + 1;
                }

                for (uint32_t i = 0; i < decompressedBytes.size() / 2; i++)
                {
                    id = tempReader.ReadUInt16BE();
                    x = i / multiHeight + xOffs;
                    y = i % multiHeight + yOffs;

                    if (id != 0)
                    {
                        house->m_Items.push_back(CBuildObject(id, x, y, z));
                    }
                }

                break;
            }
            default:
                break;
        }
    }

    house->Paste(foundationItem);

    if (enableResponse)
    {
        CPacketCustomHouseResponse().Send();
    }
}

PACKET_HANDLER(CrossMessages)
{
    uint16_t command = ReadUInt16BE();
    uint8_t type = command >> 12;
    command &= 0x0FFF;

    if (type != 0u)
    {
        return;
    }

    switch (command)
    {
        case OCT_XUO_FEATURES:
        {
            g_GameFeaturesFlags = ReadUInt32BE();
            g_ConfigManager.UpdateFeatures();
            break;
        }
        case OCT_XUO_IGNORE_TILES_IN_FILTER:
        {
            g_Game.m_IgnoreInFilterTiles.clear();
            uint16_t count = ReadUInt16BE();
            for (int i = 0; i < count; i++)
            {
                g_Game.m_IgnoreInFilterTiles.push_back(
                    std::pair<uint16_t, uint16_t>(ReadUInt16BE(), 0));
            }

            uint16_t countRange = ReadUInt16BE();
            for (int i = 0; i < countRange; i++)
            {
                uint16_t rangeStart = ReadUInt16BE();
                uint16_t rangeEnd = ReadUInt16BE();
                g_Game.m_IgnoreInFilterTiles.push_back(
                    std::pair<uint16_t, uint16_t>(rangeStart, rangeEnd));
            }
            break;
        }
        case OCT_XUO_VERSION:
        {
            CPacketCrossVersion(PRODUCT_VERSION).Send();
            break;
        }
        case OCT_CAST_SPELL_REQUEST:
        {
            int id = ReadUInt32BE();
            if (id >= 0)
            {
                // the send (and, with the assistant, the macro tap) lives in
                // CGame::CastSpell
                g_Game.CastSpell(id);
            }
            break;
        }
        case OCT_USE_SKILL_REQUEST:
        {
            int id = ReadUInt32BE();
            if (id >= 0)
            {
                // the send (and, with the assistant, the macro tap) lives in
                // CGame::UseSkill
                g_Game.UseSkill(id);
            }
            break;
        }
        case OCT_RENAME_MOUNT_REQUEST:
        {
            uint32_t serial = ReadUInt32BE();
            auto text = ReadString();
            CPacketRenameRequest(serial, text).Send();
            break;
        }
        default:
            break;
    }
}

PACKET_HANDLER(PacketsList)
{
    if (g_World == nullptr)
    {
        return;
    }

    int count = ReadUInt16BE();
    for (int i = 0; i < count; i++)
    {
        uint8_t id = ReadUInt8();
        if (id == 0xF3)
        {
            HandleUpdateItemSA();
        }
        else
        {
            Warning(Network, "unknown packet ID=0x%02X in packet 0xF7", id);
            break;
        }
    }
}

PACKET_HANDLER(MovePlayer)
{
    if (g_World == nullptr)
    {
        return;
    }

    // Pre-2.0.0 servers drive no pathfinder through this id: the 1998 handler
    // (0x465b30) only ticks its local walk queue (0x44a5f0) and reads nothing
    // from the packet.
    if (g_Config.ProtocolClientVersion < CV_200)
    {
        return;
    }

    uint8_t direction = ReadUInt8();
    g_PathFinder.Walk((direction & 0x80) != 0, direction & 7);
}

PACKET_HANDLER(Pathfinding)
{
    if (g_World == nullptr)
    {
        return;
    }

    uint16_t x = ReadInt16BE();
    uint16_t y = ReadInt16BE();
    uint16_t z = ReadInt16BE();
    g_PathFinder.WalkTo(x, y, z, 0);
}

void CPacketManager::SetCachedGumpCoords(uint32_t id, int x, int y)
{
    auto found = m_GumpsCoordsCache.find(id);
    if (found != m_GumpsCoordsCache.end())
    {
        found->second.X = x;
        found->second.Y = y;
    }
    else
    {
        m_GumpsCoordsCache[id] = GumpCoords{ x, y };
    }
}

PACKET_HANDLER(BoatMoving)
{
    // FIXME: disable BoatMoving for the 0.1.9.6 patch
    //return;
    uint32_t boatSerial = ReadUInt32BE();

    CGameObject *boat = g_World->FindWorldObject(boatSerial);
    if (boat == nullptr)
    {
        return;
    }

    const uint8_t _boatSpeed = ReadUInt8();
    (void)_boatSpeed;
    const uint8_t _movingDirection = ReadUInt8();
    (void)_movingDirection;
    uint8_t facingDirection = ReadUInt8();
    uint16_t boatX = ReadUInt16BE();
    uint16_t boatY = ReadUInt16BE();
    uint16_t boatZ = ReadUInt16BE();
    uint16_t boatObjectsCount = ReadUInt16BE();

    g_World->UpdateGameObject(
        boatSerial,
        boat->Graphic,
        0,
        boat->Count,
        boatX,
        boatY,
        (char)boatZ,
        facingDirection,
        boat->Color,
        boat->GetFlags(),
        0,
        UGOT_MULTI,
        (uint16_t)1);

    for (uint16_t i = 0; i < boatObjectsCount; i++)
    {
        uint32_t boatObjectSerial = ReadUInt32BE();
        uint16_t boatObjectX = ReadUInt16BE();
        uint16_t boatObjectY = ReadUInt16BE();
        uint16_t boatObjectZ = ReadUInt16BE();

        CGameObject *boatObject = g_World->FindWorldObject(boatObjectSerial);
        if (boatObject == nullptr)
        {
            continue;
        }

        uint8_t direction = boatObject->NPC ? ((CGameCharacter *)boatObject)->Direction : 0;
        g_World->UpdateGameObject(
            boatObjectSerial,
            boatObject->Graphic,
            0,
            0,
            boatObjectX,
            boatObjectY,
            (char)boatObjectZ,
            direction,
            boatObject->Color,
            boatObject->GetFlags(),
            0,
            UGOT_ITEM,
            (uint16_t)1);
    }
}

// ---------------------------------------------------------------------------
// Registered no-op handlers: packets the client receives but intentionally
// does nothing with. Registering them keeps them out of the "unhandled" path
// and documents the wire format.
// ---------------------------------------------------------------------------

PACKET_HANDLER(Follow)
{
} // 0x15: follow request ack, no client-side state

PACKET_HANDLER(ToggleHackMover)
{
} // 0x32: god-client hack mover toggle

PACKET_HANDLER(PopupHelpData)
{
} // 0xB7: popup help gump data, unused

PACKET_HANDLER(UltimaMessenger)
{
} // 0xBB: UO Messenger integration, unused

PACKET_HANDLER(Semivisible)
{
} // 0xC4: god-client semivisible toggle

PACKET_HANDLER(InvalidMapEnable)
{
} // 0xC6: god-client invalid map enable

PACKET_HANDLER(UserServerPing)
{
} // 0xCA: UTrip time, unused

PACKET_HANDLER(GlobalQueCount)
{
} // 0xCB: server global queue count, unused

PACKET_HANDLER(ConfigurationFile)
{
} // 0xD0: configuration file push, unused

PACKET_HANDLER(GenericAOSCommands)
{
} // 0xD7: AoS command server reply, unused

PACKET_HANDLER(CharacterTransferLog)
{
} // 0xDB: character transfer log, unused

PACKET_HANDLER(KREncryptionResponse)
{
} // 0xE3: KR encryption response, unused

PACKET_HANDLER(FreeshardList)
{
} // 0xF1: client-server time sync response, unused

// ---------------------------------------------------------------------------
// 0x2F Swing: turn the player toward the last attacked defender when a swing
// arrives, war mode is active, the player is not mid-walk and enough time has
// passed since the last step request.
// ---------------------------------------------------------------------------

// Hex-grid direction from (x1,y1) toward (x2,y2), UO encoding 0..7
static uint8_t GetDirectionAB(int x1, int y1, int x2, int y2)
{
    const int dx = x1 - x2;
    const int dy = y1 - y2;

    const int rx = (dx - dy) * 44;
    const int ry = (dx + dy) * 44;

    const int ax = abs(rx);
    const int ay = abs(ry);

    if ((ay >> 1) - ax >= 0)
    {
        return (ry > 0) ? 7 : 3; // Up(NW) : Down(SE)
    }
    if ((ax >> 1) - ay >= 0)
    {
        return (rx > 0) ? 5 : 1; // Left(SW) : Right(NE)
    }
    if (rx >= 0 && ry >= 0)
    {
        return 6; // West
    }
    if (rx >= 0 && ry < 0)
    {
        return 4; // South
    }
    if (rx < 0 && ry < 0)
    {
        return 2; // East
    }
    return 0; // North
}

PACKET_HANDLER(Swing)
{
    if (g_World == nullptr || g_Player == nullptr)
    {
        return;
    }

    Move(1); // unknown byte

    const uint32_t attacker = ReadUInt32BE();
    if (attacker != g_PlayerSerial)
    {
        return;
    }

    const uint32_t defender = ReadUInt32BE();

    constexpr int timeTurnToLastTarget = 2000;
    if (g_LastAttackObject == defender && g_Player->InWarMode() &&
        g_Walker.LastStepRequestTime + timeTurnToLastTarget < g_Ticks && g_Walker.StepsCount == 0)
    {
        CGameCharacter *enemy = g_World->FindWorldCharacter(defender);
        if (enemy != nullptr)
        {
            uint8_t dir =
                GetDirectionAB(g_Player->GetX(), g_Player->GetY(), enemy->GetX(), enemy->GetY());
            int x = g_Player->GetX();
            int y = g_Player->GetY();
            char z = g_Player->GetZ();

            if (g_PathFinder.CanWalk(dir, x, y, z) && g_Player->Direction != dir)
            {
                g_PathFinder.Walk(false, dir);
            }
        }
    }
}

void CPacketManager::Read(class CSocket *connection)
{
    if (connection->ReadyRead())
    {
        if (!connection->Read())
        {
            OnReadFailed();
            return;
        }

        CPacketMessage *parser = connection->m_MessageParser;

        while (true)
        {
            int offset = 0;
            std::vector<uint8_t> packet = parser->Read(GetPacketSize, offset);

            if (packet.empty())
            {
                break;
            }

            m_PacketsStack.push_back(packet);

            if ((int)m_PacketsStack.size() > MaxPacketStackSize)
            {
                m_PacketsStack.pop_front();
            }

            SetData((uint8_t *)&packet[0], packet.size(), offset);
            OnPacket();
        }
    }
}
