# a frissen forditott program masolata ide: app/ (az ablakos tesztek ezt inditjak)
cd "$(dirname "$0")"; S=../source/build; rm -rf app shadercache; mkdir -p app/engine app/layer app/hook
cp $S/PSVR2Clarity.exe app/; cp $S/PSVR2Clarity_XR.* $S/PSVR2Clarity_VkLayer.* app/layer/; cp $S/PSVR2Clarity_Hook.dll app/hook/; cp $S/PSVR2Clarity_Engine.exe app/engine/; cp -r $S/shaders app/shaders; cp -r $S/shaders shadercache
