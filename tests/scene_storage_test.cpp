#include <SmingCore.h>
#include <ConfigDB/Json/Format.h>
#include <Data/Stream/MemoryDataStream.h>
#include <app-data.h>
#include <cstdlib>

namespace
{
void require(bool condition, const char* message)
{
	if(!condition) {
		Serial << "FAIL: " << message << endl;
		std::exit(1);
	}
}

template <typename Object> void import(Object& object, const String& json)
{
	MemoryDataStream stream;
	stream << json;
	auto status = object.importFromStream(ConfigDB::Json::format, stream);
	require(bool(status), status.toString().c_str());
}

void check(AppData& database, int index, int blockPos = 0)
{
	AppData::Scenes scenes(database);
	require(scenes.getItemCount() == 1, "one scene survives persistence");
	auto scene = scenes[0];
	require(scene.blocks.getItemCount() == 5, "all animation blocks survive persistence");
	auto legacy = scene.blocks[0];
	require(legacy.getLight() == -1, "legacy target defaults to -1");
	require(legacy.getLightId().length() == 0, "legacy target has no UUID");
	require(legacy.color.asHsv().getCt() == 2700, "HSV temperature is unchanged");
	auto explicitLight = scene.blocks[1];
	require(explicitLight.getControllerId() == F("remote-controller"), "remote controller is retained");
	require(explicitLight.getLight() == index, "explicit light index is retained");
	require(explicitLight.getLightId() == F("remote-light"), "explicit light UUID is retained");
	require(explicitLight.color.asRaw().getWw() == 4, "warm white is unchanged");
	require(explicitLight.color.asRaw().getCw() == 5, "cold white is unchanged");
	require(scene.blocks[2].getLight() == 8, "another light has its own selector");
	require(scene.blocks[2].color.asPreset().getId() == F("remote-preset"), "preset reference is unchanged");
	auto block = scene.blocks[3];
	require(block.getId() == F("block-one"), "block id is retained");
	require(block.getLightId() == F("block-light"), "block light UUID is retained");
	require(block.getControllerId() == F("block-controller"), "block controller is retained");
	require(block.getPos() == blockPos, "block position is retained");
	require(block.color.getTag() == AppData::ContainedAnimationBlock::ContainedColor::Tag::Hsv,
	        "block color keeps its HSV variant");
	require(block.color.asHsv().getCt() == 3000, "block HSV temperature is unchanged");
	require(int(block.color.asHsv().getS().asInt64()) == 100, "block HSV saturation is unchanged");
	require(block.from.getTag() == AppData::ContainedAnimationBlock::ContainedFrom::Tag::Preset,
	        "block fade start keeps its Preset variant");
	require(block.from.asPreset().getId() == F("fade-preset"), "block fade start preset is unchanged");
	require(block.transition.getD() == 1500, "block transition duration is unchanged");
	require(block.transition.getT() == 2, "block transition type is unchanged");
	require(block.transition.getS() == 0, "block transition start is unchanged");
	require(block.transition.getCmd() == F("color"), "block transition command is unchanged");
	require(block.transition.getQ() == F("queue-a"), "block transition queue is unchanged");
	require(block.transition.getR(), "block transition repeat flag is unchanged");
	auto second = scene.blocks[4];
	require(second.getId() == F("block-two"), "second block id is retained");
	require(second.getLightId().length() == 0, "second block needs no light UUID");
	require(second.getPos() == 5, "second block position is retained");
	require(second.color.getTag() == AppData::ContainedAnimationBlock::ContainedColor::Tag::Raw,
	        "second block color keeps its RAW variant");
	require(second.color.asRaw().getR() == 10 && second.color.asRaw().getG() == 20 &&
	            second.color.asRaw().getB() == 30, "second block RGB is unchanged");
	require(second.color.asRaw().getWw() == 40 && second.color.asRaw().getCw() == 50,
	        "second block white channels are unchanged");
	require(second.from.getTag() == AppData::ContainedAnimationBlock::ContainedFrom::Tag::Hsv,
	        "second block fade start keeps its HSV variant");
	require(int(second.from.asHsv().getH().asInt64()) == 200, "second block fade start hue is unchanged");
}

void checkPresets(AppData& database)
{
	AppData::Presets presets(database);
	require(presets.getItemCount() == 2, "both preset formats survive persistence");
	auto legacy = presets[0];
	require(legacy.getFavorite(), "legacy controller favorite is unchanged");
	require(legacy.lightFavorites.getItemCount() == 0, "legacy presets need no light overrides");
	require(legacy.color.asHsv().getCt() == 2700, "preset temperature is unchanged");
	auto indexed = presets[1];
	require(indexed.getLightType() == F("WWCW"), "indexed RAW profile survives");
	require(indexed.rawChannels.getItemCount() == 2, "indexed RAW channel count survives");
	require(indexed.rawChannels[0] == 250 && indexed.rawChannels[1] == 750, "indexed RAW values survive");
	require(indexed.lightFavorites.getItemCount() == 2, "independent light overrides survive");
	require(indexed.lightFavorites[0].getLightId() == F("uuid-one"), "favorite uses stable UUID");
	require(indexed.lightFavorites[0].getFavorite(), "favorite membership survives");
	require(!indexed.lightFavorites[1].getFavorite(), "explicit removal survives");
}
} // namespace

void init()
{
	Serial.begin(115200);
	Serial.systemDebugOutput(true);
	fileSetFileSystem(&IFS::Host::getFileSystem());
	{
		AppData database("scene-data");
		{
			auto presets = AppData::Presets(database).update();
			require(bool(presets), "preset store can be updated");
			import(presets, F(R"([
				{"id":"legacy","name":"Warm","favorite":true,
				 "color":{"hsv":{"h":0,"s":0,"v":60,"ct":2700}}},
				{"id":"indexed","name":"White mix","light_type":"WWCW","raw_channels":[250,750],
				 "light_favorites":[{"light_id":"uuid-one","favorite":true},
				                    {"light_id":"uuid-two","favorite":false}]}
			])"));
		}
		checkPresets(database);
		{
			auto scenes = AppData::Scenes(database).update();
			require(bool(scenes), "scene store can be updated");
			import(scenes, F(R"([{
				"id": "scene-test", "name": "Test",
				"blocks": [
					{"id":"legacy-step","controller_id":"legacy-controller","pos":0,
					 "color":{"hsv":{"h":30,"s":80,"v":60,"ct":2700}}},
					{"id":"remote-step","controller_id":"remote-controller","light":7,"light_id":"remote-light","pos":0,
					 "color":{"raw":{"r":1,"g":2,"b":3,"ww":4,"cw":5}}},
					{"id":"other-step","controller_id":"remote-controller","light":8,"light_id":"other-light","pos":1,
					 "color":{"Preset":{"id":"remote-preset"}}},
					{"id":"block-one","light_id":"block-light","controller_id":"block-controller","pos":0,
					 "color":{"hsv":{"h":40,"s":100,"v":80,"ct":3000}},
					 "from":{"Preset":{"id":"fade-preset"}},
					 "transition":{"d":1500,"t":2,"s":0,"cmd":"color","q":"queue-a","r":true}},
					{"id":"block-two","pos":5,
					 "color":{"raw":{"r":10,"g":20,"b":30,"ww":40,"cw":50}},
					 "from":{"hsv":{"h":200,"s":50,"v":60}}}
				]
			}])"));
		}
		check(database, 7);
		{
			auto scenes = AppData::Scenes(database).update();
			require(bool(scenes), "scene store can be updated again");
			auto scene = scenes[0];
			auto setting = scene.blocks[1];
			setting.setLight(12);
			auto block = scene.blocks[3];
			block.setPos(3);
		}
		check(database, 12, 3);
	}
	String exported;
	{
		AppData reloaded("scene-data");
		checkPresets(reloaded);
		check(reloaded, 12, 3);
		MemoryDataStream stream;
		AppData::Scenes scenes(reloaded);
		scenes.exportToStream(ConfigDB::Json::format, stream);
		stream.moveString(exported);
	}
	{
		AppData copied("scene-copy");
		{
			auto update = AppData::Scenes(copied).update();
			require(bool(update), "copy store can be updated");
			import(update, exported);
		}
		check(copied, 12, 3);
	}
	Serial << "PASS: scene targets and animation blocks persist, reload and export/import unchanged" << endl;
	std::exit(0);
}
