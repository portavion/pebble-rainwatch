# Rainwatch

![Rainwatch for Pebble Time 2](store/banner-720x320.png)

Pebble Time 2 app that shows rain radar around your phone's GPS fix, or a location you set. The phone downloads a street basemap (zoom 9 by default, about 50 km) as a 4-bit PNG and streams each time slot's radar layer as compact RLE bytes overlaid directly on the watch. Up and Down step across the last hour and the next hour in 15-minute increments, Select jumps to the latest observed frame (or refreshes when already at Now), long-pressing Select plays an animated loop across all loaded slots, and long-pressing Select again during playback switches to zoom mode where Up and Down change the map zoom level (1-15).

<p align="center">
  <img src="store/screenshot-1-loop.gif" alt="Rainwatch animated -60m to +60m radar loop" width="200" />
  &nbsp;
  <img src="store/screenshot-2-rain.png" alt="Rainwatch approaching rain cells" width="200" />
  &nbsp;
  <img src="store/screenshot-5-splash.png" alt="Rainwatch launch splash" width="200" />
</p>

Pebble App Store: [apps.repebble.com/e3f1c265e70045559ae6d2d5](https://apps.repebble.com/e3f1c265e70045559ae6d2d5) · Source: [github.com/Portavion/pebble-rainwatch](https://github.com/Portavion/pebble-rainwatch).

Past frames come from [RainViewer](https://www.rainviewer.com/) at zoom 7, cropped into the zoom-9 map. Nowcast frames come from [LibreWXR](https://librewxr.net/) (EUMETNET OPERA, CC-BY-4.0) at zoom 9. If RainViewer is down, past slots use LibreWXR. If LibreWXR is down, future slots show "no data".

The basemap is [Esri World Street Map](https://www.arcgis.com/home/item.html?id=3b93337983e9436f8db950e38a8629af) (legacy raster export). Phone JS washes cream land to white and water to grey so cyan-yellow-red rain is the only bright colour; brown roads and town names stay. If Esri is down, the same wash runs on [OpenStreetMap](https://www.openstreetmap.org/copyright) Carto tiles (`tile.openstreetmap.de`, then `tile.openstreetmap.fr`, then `tile.openstreetmap.org`). Sources: Esri, TomTom, Garmin, FAO, NOAA, USGS, © OpenStreetMap contributors, and the GIS User Community.

## Build

```sh
pebble build
pebble install --cloudpebble
pebble install --emulator emery
```

Needs the Pebble SDK (`uv tool install pebble-tool`, then `pebble sdk install latest`) and the Core Devices / Rebble phone app with developer connection on.

## Settings

In the Pebble / Rebble phone app, tap the gear next to Rainwatch. On the emulator, `pebble emu-app-config`.

Type a city (Paris, Manchester) and Save. The phone asks Nominatim for that place, stores the coordinates, switches to Fixed, and the next time you open settings you'll see the matched name. Latitude and longitude stay under Advanced for the emulator or an exact point.

Phone GPS tries the phone first and falls back to the saved coordinates if the fix fails or is missing. Fixed location skips GPS. Until you change them, the saved point is London (51.5074, -0.1278), so the emulator still works without a GPS API. Saving a new city or coordinates recenters the radar window and drops the old map tiles. The Map zoom level slider (1-15, default 9) changes the basemap and radar window without stretching the bitmaps; the watch also persists the last zoom level changed on-device.

City search uses the public [Nominatim](https://nominatim.openstreetmap.org/) API (© OpenStreetMap contributors, [ODbL](https://www.openstreetmap.org/copyright)). One request per new city, last hit cached on the phone, no autocomplete. Requests send User-Agent `Rainwatch/1.0` and the GitHub URL.

## Buttons

- Up: 15 minutes later
- Down: 15 minutes earlier
- Select: latest observed frame (press again at Now to refresh); in zoom mode exits zoom mode
- Long-press Select: play the -60m to +60m radar loop; long-press again while playing to switch to zoom mode; in zoom mode exits zoom mode
- Up/Down in zoom mode: change map zoom 1-15 (shown in the status bar)

The footer shows the frame's real clock time. Source frames are 10 minutes apart, so a 15-minute step snaps to the nearest one.

## Checks

```sh
node tools/check-catalog.js
node tools/check-png.js
node tools/check-location.js
node tools/check-geocode.js
```