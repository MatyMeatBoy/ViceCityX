# ViceCityX en R36S

Port ARM64 para R36S, RK3326 y panel de 640×480. La referencia inicial es reVC
`a26fff4a`, rama `miami`, con librw fijado en `0ad67ee`. El launcher espera
el ejecutable y shaders en `ports/vicecityx/` y los datos de la edición
clásica de PC en `ports-datos/vicecityx/`.

## Compilación

Usa el sysroot ARM64 Focal y el overlay OpenAL/mpg123 de LibertyCityX.
El build Vulkan usa además las cabeceras y el cargador AArch64 de un sysroot
Vulkan. El script mantiene los cambios de librw en el directorio de build.

```sh
git submodule update --init -- vendor/librw
VICECITYX_NATIVE_VULKAN=1 VICECITYX_VULKAN_SYSROOT=/ruta/vulkan-arm64 \
  bash tools/r36s/build-arm64.sh /ruta/focal /ruta/overlay /ruta/build
```

La salida incluye `src/reVC` y `vulkan-shaders/`. Para generar un ZIP local
de prueba desde el build Vulkan:

```sh
python3 tools/r36s/package-candidate.py /ruta/build /ruta/ViceCityX-r36s-pre.zip --version r36s-pre
```

El ZIP se extrae en la raíz del volumen que contiene `ports/`. Incluye el
lanzador, el ELF, el catálogo SPIR-V y los hashes verificables con
`sha256sum -c SHA256SUMS`. Los datos del juego se preparan aparte en
`ports-datos/vicecityx/` con la copia de PC y el overlay de reVC
`gamefiles/`, incluidos `models/frontend_ds2.txd` y `models/ps3btns.txd`
para los iconos PS2.
El archivo `ports/vicecityx/RUNTIME-LIBRARIES.txt` lista las dependencias
dinámicas del ELF. El firmware proporciona SDL2, OpenGL y un cargador
Vulkan 1.3 con el driver del dispositivo. Las dependencias ARM64 adicionales del overlay se pueden colocar
en `ports/vicecityx/lib/` si faltan en el firmware.

El lanzador selecciona Vulkan y propone 60 FPS.
`VICECITYX_RENDERER=gles` permite comparar el backend SDL2 del mismo build.
Los perfiles nuevos arrancan con mandos Classic, estilo DualShock 2 y cámara
de mando. Las preferencias guardadas del usuario tienen prioridad.
El launcher asigna Cruz abajo, Círculo a la derecha, Cuadrado a la
izquierda y Triángulo arriba para el GUID GO-Super comprobado. Un archivo de
mapeo SDL explícito tiene prioridad.
El juego guarda las partidas en `ports-datos/vicecityx/userfiles/` y las
trazas y cachés del lanzador en `ports-datos/vicecityx/cache/vicecityx/`.

## Vulkan y ritmo de cuadros

El arranque compila los pipelines inmediatos. El perfil de mundo guarda
las combinaciones que el juego llega a usar y las precarga en el siguiente
arranque. El archivo binario de caché se admite sólo si coinciden fabricante,
dispositivo y UUID del driver Vulkan. El catálogo de ViceCityX lleva su
propia versión. El backend y sus hooks provienen de LibertyCityX,
`82d3241a`, con los shaders de color y mundo de Vice City.

El launcher propone un límite de 60 FPS y admite `VICECITYX_FPS=30` para
comparar la lógica. Se deben verificar 30/60 con los mismos inputs antes
de dar la cadencia por validada. Separar tiempo al primer cuadro, intervalos
de presentación, p95, p99, peor cuadro, creaciones de pipeline, GPU y esperas
de streaming. Comparar arranque en frío y caliente con el mismo recorrido.
Además de conducción, incluir lluvia, entrada a un interior, helicóptero,
cinemática, audio y guardado/carga en un perfil aislado. La prueba física
de R36H se registra por separado de una R36S.

## Referencias

- [SilentPatch VC](https://github.com/CookiePLMonster/SilentPatch/blob/4aec736c4ebb2c48caae17c484fd4f7af077da91/CHANGELOG-VC.md).
  Comparar cada corrección con la versión de librw y las rutas de tiempo del motor.
- [Framerate Vigilante](https://github.com/GTAmodding/FramerateVigilante/blob/5f8191f7308e1d7623768b396f867a8a2cccf27d/FramerateVigilante/FramerateVigilante.cpp).
  La variante de Vice City da casos de prueba para rotor, ruedas, frenado y sirena.
- [Vulkan Pipeline Cache](https://docs.vulkan.org/spec/latest/chapters/pipelines.html).
  La caché del driver y el catálogo de combinaciones de render son archivos distintos.
