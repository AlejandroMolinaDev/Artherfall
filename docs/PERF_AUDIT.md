# AETHERFALL — Auditoría de rendimiento (CPU / memoria)

Reglas de esta pasada (impuestas por el usuario):
1. **Cero cambios visuales / de UI** (nada en `Source/GUI`, `PluginEditor`, parámetros expuestos).
2. **Invarianza del audio**: salida idéntica, o residuo < **-120 dBFS** en un null test contra la versión original.
   Sin cambios de topología, carácter, latencia reportada ni comportamiento de parámetros.
3. **Tiempo real**: nada de asignaciones, locks, syscalls ni excepciones en el hilo de audio.

## 1. Arquitectura del hilo de audio

`AetherfallProcessor::processBlock` (JUCE 8, C++20, CMake/Ninja) → `juce::ScopedNoDenormals` (FTZ/DAZ para todo el
bloque) → copia mono→estéreo → transporte + MIDI → trozos de control de ≤ 64 muestras (`processChunk`):

1. `ParameterCache::refresh()` (≈390 cargas atómicas por trozo) y `ModulationEngine::process` (LFO, env, seq,
   caos, analizador, matriz → valores efectivos).
2. Copia seca retrasada por la latencia (`dryDelay`) + medidores de entrada.
3. `InputStage` → `FXChain` (8 slots, solo/paralelo, compensación de latencia) → `AtmosCore` (FDN16 en doble
   precisión) → copia para el analizador de espectro (AbstractFifo) → `OutputStage`.

Todo el estado se reserva en `prepareToPlay` (DelayLine, buffers de módulos, Oversampling, FFT). Revisado: no hay
`new`/`delete`/`push_back`/`std::string`/locks dentro de `process*`. La FFT de JUCE (fallback en Linux/Windows) usa
`alloca` (32 KB) para su scratch: sin heap.

## 2. Metodología de medida

- **Arnés de null test** (`tests/NullTestHarness.cpp`, tag oculto `[.null]`): señal determinista (ruido blanco 1 s,
  impulso, barrido logarítmico 20 Hz–20 kHz de 3 s, 1.5 s de cola) a través de **128 escenarios**: los 63 presets
  de fábrica, cada uno de los 18 módulos (por defecto + 2 ajustes aleatorios con semilla), automatización del core
  (colores, freeze, calidad, shimmer, tamaño/decay), de las etapas de entrada/salida (cada on/off y curva), de la
  cadena (on/off, solo, paralelo, reordenaciones que cambian la latencia), MIDI + transporte, 44.1 kHz con bloques
  irregulares (1…1024), 96 kHz y los 3 modos de calidad. Modo `record` (verifica además que dos renders sean
  idénticos) y `compare` (residuo de pico en dBFS por escenario, falla > -120 dBFS).
- **Coste**: el reloj del contenedor fluctúa ±25 % entre ejecuciones, así que la métrica principal son las
  **instrucciones ejecutadas dentro de `processBlock`** (callgrind, determinista); el tiempo real es secundario.

```bash
# referencia con la versión original
AETHERFALL_NULL_DIR=/ruta AETHERFALL_NULL_MODE=record  ./build/tests/AetherfallTests_artefacts/Release/AetherfallTests "[.null]"
# tras cada cambio
AETHERFALL_NULL_DIR=/ruta AETHERFALL_NULL_MODE=compare ./build/tests/AetherfallTests_artefacts/Release/AetherfallTests "[.null]"
# perfil
AETHERFALL_NULL_DIR=/ruta AETHERFALL_NULL_FILTER=core_only_default valgrind --tool=callgrind \
  --toggle-collect='aetherfall::AetherfallProcessor::processBlock*' ./build/tests/.../AetherfallTests "[.null]"
```

## 3. Perfil de la versión original (instrucciones en `processBlock`, 6.5 s @ 48 kHz)

| Escenario | Total | FDN16 | OutputStage | Color core | InputStage | Otros |
|---|---|---|---|---|---|---|
| Solo core | 2.315 G | 55 % | 11 % | 8.6 % | 5 % | core sin FDN 13 % |
| Cadena típica (5 módulos) | 3.684 G | 47 % | 7 % | 5.4 % | 3 % | Saturator 7 %, Granular 5 %, Tape 4 % |
| Cadena pesada (8 módulos) | 6.551 G | 27 % | 4 % | 3 % | 2 % | Spectral 19 %, PitchTracker 9 %, MultiTap 7 %, Drone 7 %, Resonator 7 % |

Detalle por línea (build con `-g`): la Hadamard de 16 puntos del FDN no se desenrollaba (≈170 M instrucciones,
7 % del total, más de la mitad en control de bucle); `DelayLine::tap` (índice enmascarado) ≈ 237 M; `flushDenormal`
≈ 97 M; `clamp` ≈ 77 M; comprobaciones por muestra y línea del shimmer/saturación/interpolación ≈ 37 M.

## 4. Hallazgos priorizados

| # | Hallazgo | Tipo | Riesgo de audio | Prioridad |
|---|---|---|---|---|
| 1 | FDN16: Hadamard con bucles en tiempo de ejecución | control de bucle | ninguno (mismas operaciones) | **Alta** |
| 2 | FDN16: por línea y muestra se reevalúan ramas invariantes (`linear`, shimmer, saturación), índices de los 4 taps cúbicos calculados por separado, signos ±1 multiplicados | cálculo redundante / ramas | ninguno | **Alta** |
| 3 | FDN16: estructura AoS (16 DelayLine + filtros separados) impide vectorizar la aritmética por línea (rampas, fasores, all-pass, shelves) | vectorización | ninguno si se conserva el orden de operaciones | Media (cambio grande) |
| 4 | OutputStage: `log10` + `pow` del ducker y `pow` del glue por muestra aunque estén apagados (multiplicados por 0) | cálculo muerto | ninguno (resultado exacto 1) | **Alta** |
| 5 | Color del core: 16 biquads double por muestra aunque el color sea Clean (necesarios para cambios sin clic) | vectorización | ninguno si se conserva el orden | Media |
| 6 | PitchTracker (Drone / analizador): diferencia YIN = reducción serie en double (limitada por latencia) | dependencias | ninguno con acumuladores independientes por tau | Media |
| 7 | Saturator: `shape(mode, bias)` (exp/sin según modo) recalculado por muestra con bias constante | cálculo redundante | ninguno | Media |
| 8 | StereoEngine: cos/sin de pan y orbit calculados dos veces por muestra (ruta completa y ruta de agudos) | cálculo redundante | ninguno | Baja-media |
| 9 | Spectral: ventana de análisis con índice módulo por muestra de la trama; FFT fallback de JUCE hace FFT compleja de tamaño n para entrada real | memoria / algoritmo | FFT distinta = redondeo distinto (no bit-exacto) | Baja |
| 10 | Granular: recorre los 64 granos por muestra aunque haya pocos activos | ramas | ninguno si se conserva el orden de suma | Baja |
| 11 | Denormales: `ScopedNoDenormals` cubre todo `processBlock`; `flushDenormal` (umbral 1e-15) además en lazos | — | quitarlo cambia el audio (< -200 dB) pero no es bit-exacto | No se toca |
| 12 | `setLatencySamples` se llamaba desde el hilo de audio cuando cambia la latencia (Spectral añadido/quitado) y desde `reset()` (que VST3 puede llamar en tiempo real); notifica a los listeners bajo un lock y en VST3 encamina un mensaje | tiempo real | ninguno | **Resuelto** (ver §5) |

Descartados por la regla de invarianza: saltarse filtros cuando su mezcla es 0 (color del core, HPF/LPF, bass mono,
difusores bloom): su estado debe seguir corriendo para que activarlos no cambie el audio ni haga clic; aproximar
`exp`/`sin`/`pow` en los saturadores; cambiar la FFT.

## 5. Resultados (Fase 2)

Cada cambio: compilar, null test de los 128 escenarios, medir instrucciones (y coste con caché cuando cambia la
disposición de memoria); se conserva solo si es exacto (o < -120 dBFS) y mejora de forma medible. **Todos los
cambios conservados son bit-exactos (128/128 escenarios, residuo -inf dBFS).** Porcentajes respecto al commit
anterior.

| # | Cambio | Instr. solo core | Instr. cadena típica | Otros | Commit |
|---|---|---|---|---|---|
| O1 | OutputStage: sin log10/pow muertos (ducker/glue apagados), umbral y 1/ratio por trozo | -3.0 % | -1.8 % | etapas automatizadas -1.5 % | 8369a6b |
| O2a | FDN: Hadamard desenrollada en compilación | -6.7 % | -4.1 % | | de86238 |
| O2b | DelayLine: índice base compartido en tapLinear/tapCubic | -1.7 % | -2.0 % | | 8cdc87e |
| O2c | FDN: invariantes por muestra fuera del bucle de líneas, signos ±1 constantes | -3.2 % | -1.4 % | pesada -0.8 % | 9d776a3 |
| O4 | PitchTracker: 4 retardos a la vez (acumuladores independientes) | — | — | pesada -1.3 % | 7178016 |
| O5 | Color del core: banco SoA de 8 biquads | -2.7 % | -1.6 % | | 11c2420 |
| O7 | Saturator: curva fuera del bucle, shape(bias) una vez | — | -1.2 % | | 24c1b25 |
| O8 | StereoEngine: cos/sin de pan/orbit una vez por muestra | — | ≈0 (pan/orbit apagados) | escenario con pan+orbit -1.9 % | d211a58 |
| O9 | FDN16 en SoA + memoria por línea desplazada una línea de caché | CEst -5.4 % | CEst -4.1 % | shimmer -3.8 %, pesada -2.2 %; fallos L1 -28 % | 57a628a |
| O10 | MultiTap: constantes de paneo por trozo | — | — | escenario multitap -0.8 % | 2c64a8d |
| O12 | Granular: solo granos activos (máscara de bits, mismo orden de suma) | — | -3.0 % | | 823e0a8 |

**Tiempo real (hallazgo 12, aprobado por el usuario):** el hilo de audio ya no llama a `setLatencySamples`; solo
publica la latencia deseada en un `std::atomic<int>` y un `juce::Timer` de 30 ms en el hilo de mensajes la comunica
al host (`reportPendingLatency`). `prepareToPlay` (nunca en tiempo real) la reporta al momento. La compensación
interna de la ruta seca sigue aplicándose en el mismo trozo de audio; solo el aviso al host llega ≤ 30 ms después.
Null test 128/128 bit-exacto; test nuevo que comprueba que `processBlock` no notifica al host y el tic del hilo de
mensajes sí; test de host (VST3 real) en verde.

Descartados tras medir (revertidos): banco SoA para el crossover de InputStage (0.00 %: el compilador ya lo
optimizaba); disposición intercalada de las 16 líneas del FDN (menos instrucciones pero 1 de 8 `double` útil por
línea de caché en las lecturas: peor con shimmer).

### Total: versión original → final

| Escenario | Instrucciones | Coste estimado con caché (CEst) |
|---|---|---|
| Solo core | 2.315 G → 1.874 G (**-19.0 %**) | 2.486 G → 1.997 G (**-19.7 %**) |
| Cadena típica (5 módulos + shimmer) | 3.684 G → 3.072 G (**-16.6 %**) | 3.905 G → 3.241 G (**-17.0 %**) |
| Preset "Ice Cathedral" (shimmer) | 3.233 G → 2.742 G (**-15.2 %**) | 3.440 G → 2.899 G (**-15.7 %**) |
| Cadena pesada (8 módulos) | 6.551 G → 5.812 G (**-11.3 %**) | 6.903 G → 6.110 G (**-11.5 %**) |

Tiempo real, los 128 escenarios (832 s de audio), 4 pasadas intercaladas: **34.9 s → 28.5 s (-18.4 %)**; cada
pasada de la versión final fue más rápida que todas las de la original. En este contenedor: 4.2 % → 3.4 % de un
núcleo de media.

Seguridad en tiempo real: ningún cambio añade asignaciones, locks ni llamadas al sistema (la memoria del FDN se
reserva en `prepare`, los temporales son `std::array` en pila). Suite completa (`ctest`: unitarios, `[audit]`,
`[gui]`, 13 escenarios de host contra el `.vst3`): 104/104 en verde.

## 6. Pendiente

- **FFT de Spectral** (78 % del módulo): la FFT genérica de JUCE en Linux/Windows hace una FFT compleja de tamaño n
  para entrada real. Una FFT más rápida (empaquetar L+R en una compleja, pffft, IPP) cambia el redondeo: no es
  bit-exacta; habría que medir si queda < -120 dBFS (con la realimentación del shimmer espectral). En macOS JUCE ya
  usa Accelerate.
- Difusores early/bloom de ATMOS CORE en 2 carriles (L/R): ganancia esperada pequeña (como el crossover de
  InputStage); no intentado.
- Micro-optimizaciones de Resonator / Drone / ModFX / TapeDelay (constantes por voz fuera del bucle): coste ya
  repartido, ganancia esperada < 1 % por módulo.
- Ventana de análisis de Spectral sin módulo por muestra (dos tramos contiguos): ≈ 2 % del módulo.
