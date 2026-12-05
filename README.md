# Juvenal ESP32-S3 — interface de voz

Firmware do assistente Juvenal para ESP32-S3 N16R8, com INMP441, MicroWakeWord local, face GC9A01/LVGL, painel e integração com o Juvenal Server. Projeto ESP-IDF **5.4.4**, repositório juvenal_esp_v2. A palavra pronunciada é Juvenal; juvehnal identifica o modelo fonético.

## Servidor complementar — Juvenal Server

Este firmware se integra ao **[Juvenal Server — juvenal_esp_v2_server](https://github.com/antonio-abrantes/juvenal_esp_v2_server)**, o backend Python responsável pelo processamento da conversa.

O servidor recebe o áudio do ESP32 por WebSocket, transcreve a fala com Parakeet ou faster-whisper, consulta o provedor de IA e mantém o contexto e a persona do Juvenal. Conforme a configuração, sintetiza a resposta com Piper e devolve PCM ao ESP32, reproduz no próprio servidor ou entrega texto a um endpoint HTTP. Também controla a continuidade da conversa e seu timeout de inatividade.

No painel do servidor, **Ao Vivo** acompanha a conversa e mostra o nível e a saturação do microfone durante a captura. **Automações** envia avisos falados e expressões ao ESP32. Personalidade, perfis de IA, conhecimento cadastrado, memória de ações do Home Assistant e diagnóstico são administrados no servidor. [Painel do Juvenal Server](https://github.com/antonio-abrantes/juvenal_esp_v2_server#painel-do-servidor)

Para usar o modo conversacional WebSocket/TTS, execute o servidor e configure sua URL e a credencial do dispositivo no firmware. O ESP32 cuida da wake word local, captura do microfone, reprodução I2S, tela e LED; o servidor cuida de STT, IA e TTS. Os projetos têm repositórios independentes; a pasta local do backend neste workspace é projects/juvenal_server.

### Como tudo se conecta

<p>
  <a href="docs/juvenal-arquitetura.png">
    <img src="docs/juvenal-arquitetura.png" alt="Arquitetura Juvenal: ESP32 envia fala e recebe voz por WebSocket; servidor Python transcreve, consulta a IA e executa ferramentas opcionais como Home Assistant" width="300" height="300">
  </a>
</p>

[Ampliar arquitetura (PNG)](docs/juvenal-arquitetura.png) · [Versão vetorial (SVG)](docs/juvenal-arquitetura.svg)

O ESP ouve e fala; o Python coordena a conversa, consulta a IA e executa as ferramentas solicitadas por ela. A imagem mostra o modo de áudio no ESP e a integração opcional pela API do Home Assistant.

## Home Assistant

A integração opcional com o Home Assistant roda no [Juvenal Server](https://github.com/antonio-abrantes/juvenal_esp_v2_server#home-assistant). No modo padrão api, a IA do HA interpreta o comando e sua resposta é reproduzida neste ESP; no modo text_endpoint, o receptor assume a fala e o ESP não reproduz essa resposta. Não é necessário cadastrar ações no padrão atual.

Ativação, modo e credenciais HASS_* ficam no .env privado do Python; alternar exige apenas reiniciar o servidor, sem regravar este firmware. Etapa concluída por aceite do usuário em 14/11/2026, com funcionamento relatado; cenários complementares estão no guia do servidor.

## Estado atual e evidências

| Entrega | Situação |
|---|---|
| v0.1.0: boot, PSRAM, INMP441, modelo e wake/LED | Validação física histórica em 10/11/2026 |
| Visual v0.4 do projeto separado juvenal_http_teste | Instalada, compilada e parcialmente validada pelo usuário; WAV/HTTP POST, sem WS/TTS/MAX98357A |
| Integração da fase 03 neste principal | Boot e sessões PCM/playback comprovados; continuidade, LED de inicialização e boca aprovados pelo usuário em 14/11 |
| WS v1 sob demanda e PCM16 para o servidor | Três entradas por VAD/STT/IA e playback confirmado; primeira fala de6,46s demonstra reutilização do ring |
| MAX98357A + alto-falante, GPIO15/16/17 | Conectados e funcionais em teste isolado ESP-IDF5.4.4 com som real; USB5V e GND comum |
| Retorno PCM e driver MAX98357A | Três respostas com playback confirmado e retorno à espera; qualidade e cenários de falha ainda sem avaliação abrangente |
| Painel/manual WAV herdados seletivamente da v0.4 | Portados/adaptados; regressão manual completa pendente |
| Boot LED, volume e boca por PCM | LEDs e boca aprovados na placa; volume/persistência sem aceite específico |
| Ganho digital configurável e restauração do padrão | Implementados no firmware e no Ao Vivo do servidor. Compilação, gravação e validação desta revisão na placa ficam para depois. |
| Push button no GPIO1 e LED RGB externo | A montagem foi validada pelo usuário. O botão abriu a sessão com saudação e encerrou a escuta no servidor de desenvolvimento no Windows. Pausa e retomada também foram observadas na placa. |
| Home Assistant via servidor Python | Etapa concluída por aceite do usuário; sem alteração de firmware para ativar/alternar modos |

A etapa Home Assistant/persona foi concluída no servidor. A fase03 mantém pendências próprias de robustez/operação; os aceites relatados de áudio, continuidade, LED e boca estão separados de volume e cenários negativos ainda não detalhados. A Visualv0.4 experimental continua separada. AGENTS.md e os guias históricos da v0.1.0 registram a baseline; este README e o [guia de integração](docs/10-integracao-servidor-ws.md) descrevem o código corrente.

## Fluxo implementado

Na espera, o MicroWakeWord reconhece Juvenal no próprio ESP. A palavra de ativação reserva o estado, pausa a inferência, sinaliza três verdes e abre o WebSocket autenticado da conversa. PCM16 mono a 16 kHz segue para STT/IA no servidor. Após a resposta, a escuta reabre na mesma conexão. Inatividade, despedida, erro ou pedido pelo botão encerram a interação e liberam a detecção por voz. Os eventos em espera usam uma conexão própria quando habilitados.

O servidor seleciona um único destino: endpoint textual, áudio local ou PCM de retorno ao ESP. A primeira configuração preservou endpoint; o usuário posteriormente selecionou esp32 e desligou a captura local do Windows. O firmware privado habilita TX para a montagem validada. Áudio retorna nos turnos destinados ao ESP, incluindo respostas da API HA; o modo textual HA delega a fala ao receptor. O painel do ESP mantém gravação, escuta/download, descarte, envio manual WAV/HTTP e diagnósticos. Há formulários separados para o servidor WebSocket e o webhook WAV de diagnóstico; nenhum deles altera a saída textual do Python. Uma mesma wake não envia pelos dois transportes.

### Inicialização e painel local do ESP32

LED amarelo piscando ao iniciar/conectar; verde por cerca de2s quando recursos locais, primeiro PCM e Wi-Fi estiverem prontos; depois a lógica normal. Falhas detectáveis ficam em vermelho piscando, inclusive Wi-Fi perdido. A recuperação da rede repete a confirmação verde. O prazo de30s sinaliza falha de inicialização pendente e não limita captura de voz. O controlador do LED é independente do LCD/LVGL.

Abra `http://IP_DO_ESP32` na porta `80`, usando o endereço mostrado no log serial e as credenciais de `main/juvenal_web_credentials.h`. O painel do servidor Python usa a porta `8000` por padrão.

| Controle | Função |
|---|---|
| **Volume do alto-falante** | Ajusta a saída do MAX98357A de 0 a 100%. O nível do áudio reproduzido também movimenta a boca na tela. |
| **Ganho do microfone** | Ajusta o ganho digital da conversa WebSocket de 0,50× a 2,50×. O valor passa a valer na próxima escuta. **Restaurar padrão** volta a 1,60×, o mesmo ganho fixo da versão anterior. |
| **Servidor de voz – WebSocket** | Configura a URL de conversa. **Usar padrão do firmware** retoma o endereço definido ao compilar. |
| **Eventos do servidor** | Ativa a conexão usada para receber avisos falados e expressões. |
| **Repouso do rosto** | Define quanto tempo a tela espera antes de entrar em repouso. |
| **Botão GPIO1** | Exibe o nível da entrada e o total de apertos reconhecidos desde o boot. |
| **Webhook WAV e teste do microfone** | Configura o destino de diagnóstico e permite gravar até seis segundos, ouvir, baixar, enviar ou descartar o WAV. O teste usa seu ganho fixo. |

Volume e ganho são salvos na NVS entre interações. Aguarde **Salvo no ESP32** antes de reiniciar a placa. Os dois ajustes também estão disponíveis no **Ao Vivo** quando o servidor tem o IPv4 e as credenciais do painel da placa. O MicroWakeWord recebe o áudio original. [Configuração de áudio no servidor](https://github.com/antonio-abrantes/juvenal_esp_v2_server/blob/develop/docs/esp32-websocket-mic.md#áudio-no-ao-vivo)

### Repouso do rosto

O rosto entra em repouso após **270 segundos (4 min 30 s)** em espera por padrão. No painel local, abra **Repouso do rosto**, informe um valor inteiro de 1 a 86.400 segundos e clique em **Salvar tempo de repouso**. O novo tempo começa a contar se o Juvenal estiver em espera. Aguarde **Salvo no ESP32** antes de reiniciar para manter o ajuste. Depois da primeira instalação deste firmware, o painel permite alterar o tempo sem recompilar.

O log serial `Repouso visual iniciado` informa o tempo real de espera e o limite aplicado. A expressão `sleepy` enviada por um evento pode aparecer antes do repouso automático. A wake word continua ativa em repouso e a inatividade da conversa continua sob controle do servidor.

### Alterar o servidor pelo painel

No painel local autenticado, a seção **Servidor de voz — WebSocket** permite salvar `ws://IP:8000/ws/esp` ou `wss://DOMINIO/ws/esp`. A URL não pode conter usuário, senha, token, query ou fragmento. Identidade/token continuam nos headers privados já configurados. A credencial do dispositivo deve corresponder no servidor de destino; trocar apenas a URL não cria outra credencial.

O padrão é `JUVENAL_WS_URL`, compilado do header privado `main/juvenal_secrets.h`. O ESP não lê o `.env` do Python. A URL salva pelo painel tem prioridade e permanece na NVS após reiniciar; **Usar padrão do firmware** remove o override. Alterar o header compilado não substitui um override já salvo. Mudanças valem na próxima conversa, sem interromper a sessão atual; aguarde **Salvo no ESP32** antes de desligar/reiniciar. A gravação NVS ocorre entre interações, junto ao mecanismo existente de volume.

Exemplos na rede do autor: Orange Pi `ws://192.168.100.131:8000/ws/esp`; Windows `ws://192.168.100.96:8000/ws/esp`. Com WSS, o certificado continua sendo verificado e é necessário relógio sincronizado. WS local continua sem exigir sincronização NTP para conectar. O painel usa o mesmo usuário/senha privados de antes, na porta 80 da LAN; não deve ser publicado na internet.

Esse recurso requer um primeiro build/flash desta atualização. Depois, trocar o endereço pelo painel dispensa novo flash. Implementação entregue, persistência/troca ainda pendentes de avaliação na placa. Protocolo de voz, pinos, áudio, face e LED preservados.

As consultas de clima/câmbio/notícias são configuradas e executadas **no servidor Python**, não no ESP; as respostas usam o TTS/WS existente. Veja o [módulo internet do servidor](https://github.com/antonio-abrantes/juvenal_esp_v2_server/blob/develop/docs/internet.md).

### Hardware e conexão rápida

<p>
  <a href="docs/juvenal-esquema-ligacoes.png">
    <img src="docs/juvenal-esquema-ligacoes.png" alt="Esquema de ligações do Juvenal: INMP441, GC9A01, MAX98357A, alto-falante e alimentação com GND comum" width="600">
  </a>
</p>

[Ampliar esquema (PNG)](docs/juvenal-esquema-ligacoes.png) · [Versão vetorial (SVG)](docs/juvenal-esquema-ligacoes.svg)

Esquema funcional com a pinagem do projeto; a posição dos bornes no desenho não indica a ordem física dos conectores da placa.

| INMP441 | ESP32-S3 | Cor do fio desta montagem |
|---|---|---|
| `VDD` | `3V3` | Vermelho |
| `GND` | `GND` | Preto 1 |
| `L/R` | `GND` (canal esquerdo) | Preto 2 |
| `SCK` / `BCLK` | `GPIO12` | Laranja |
| `SD` / `DOUT` | `GPIO10` | Verde |
| `WS` / `LRCLK` | `GPIO11` | Amarelo |

**LED integrado:** WS2812/compatível endereçável, `GPIO48`. **Nunca alimentar o INMP441 em 5 V.** As cores identificam os fios *desta montagem*, não são um padrão de mercado. Veja [hardware e montagem](docs/02-hardware-e-ligacoes.md).

### Botão e LED RGB opcionais

O Juvenal pode ser montado apenas com o hardware do esquema principal. O botão acrescenta um controle manual. O RGB externo espelha o LED integrado e usa PWM para ajustar o brilho. Quando os acessórios estão desconectados, a palavra de ativação continua sendo a entrada da conversa e o LED integrado indica o estado.

| Acessório | Ligação no ESP32-S3 |
|---|---|
| Push button momentâneo | Um terminal do contato em `GPIO1`, marcado `1`, e o outro em `GND`. O botão usa o pull-up interno. |
| Módulo LED RGB de cátodo comum | `R` em `GPIO5`, `G` em `GPIO6`, `B` em `GPIO21` e `GND` no terra comum. Use os resistores do módulo. Um LED avulso precisa de um resistor em série por cor. |

No botão de quatro pernas, meça em continuidade com a placa desligada. Use o par que fica aberto ao soltar e fecha ao apertar. [Desenho das ligações do botão](docs/ligacao-push-button-juvenal.png)

| Gesto | Resultado |
|---|---|
| Toque curto em espera | Abre a conversa, toca uma saudação sintetizada e só então inicia a escuta. |
| Toque curto durante a conversa | Encerra a escuta e descarta a captura parcial. Se o turno já estiver em processamento ou reprodução, aguarda sua conclusão. |
| Segurar por 3 segundos | Entra em pausa após o turno em processamento ou reprodução, se houver. Os LEDs piscam roxo três vezes e apagam. |
| Segurar por 3 segundos quando pausado | Os LEDs piscam roxo três vezes e o Juvenal volta a aguardar a palavra de ativação. |

O botão requer uma versão do Juvenal Server que aceite a ativação por botão e tenha reprodução PCM no ESP disponível. Faça a validação no ambiente de desenvolvimento e promova a revisão validada à produção pelo repositório. [Protocolo e validação manual](docs/10-integracao-servidor-ws.md#ativação-e-encerramento-pelo-botão)

## Configuração privada

Copie main/juvenal_secrets.example.h para main/juvenal_secrets.h e main/juvenal_web_credentials.example.h para main/juvenal_web_credentials.h apenas se os arquivos locais ainda não existirem. Os dois arquivos reais são ignorados pelo repositório; nunca force sua inclusão. Exemplos públicos estão vazios/desativados.

- Wi-Fi: JUVENAL_WIFI_SSID e JUVENAL_WIFI_PASSWORD.
- Transporte: JUVENAL_AUTO_TRANSPORT_WS=true e JUVENAL_WS_URL=ws://IP_DO_SERVIDOR:8000/ws/esp.
- Identidade/token: JUVENAL_WS_DEVICE_ID e JUVENAL_WS_DEVICE_TOKEN iguais a ESP_DEVICE_ID/TOKEN no .env privado do servidor.
- Painel ESP: usuário/senha próprios; senha com pelo menos 12 caracteres. HTTP porta 80, somente rede privada protegida.
- Diagnóstico WAV: JUVENAL_API_KEY e JUVENAL_WEBHOOK_URL próprios; o painel mantém override em NVS.
- Speaker: GPIO15=BCLK, GPIO16=WS/LRC e GPIO17=DOUT/DIN. A montagem está validada e JUVENAL_SPEAKER_ENABLED=true no arquivo privado local; o exemplo público mantém ativação explícita false. MAX98357A recebe USB5V/GND comum, GAIN/SD soltos e SPK- nunca no GND.
- Acessórios: `JUVENAL_BUTTON_ENABLED` e `JUVENAL_EXTERNAL_RGB_ENABLED` vêm como `true`. Para desabilitar um recurso e liberar seus GPIOs, defina a respectiva opção como `false` em `main/juvenal_secrets.h` e recompile. A desconexão física dos acessórios pode ser feita com a placa desligada, usando o firmware padrão.

Se os arquivos privados já foram preparados neste workspace, preserve-os; confira apenas IP/porta se a rede mudar. O servidor precisa ser alcançável pelo ESP, sem localhost. WS sem TLS exige LAN protegida. WSS usa bundle de certificados e sincronização de relógio.

## Build e flash pelo usuário

Abra terminal com ESP-IDF **5.4.4** ativado. A estrutura CMake e o target esp32s3 foram mantidos; não é necessário trocar target/SDK a cada ciclo.

~~~powershell
Set-Location -LiteralPath 'C:\Projects\Juvenal_v2\projects\juvenal_esp'
$env:IDF_TARGET = 'esp32s3'
idf.py build
idf.py -p COM5 flash monitor
~~~

COM5 é a porta fornecida no teste recente; confira se reconectar a placa. Ctrl+] sai do monitor. Não executar erase-flash, fullclean ou set-target como rotina. O build prepara os artefatos; o flash substitui o firmware instalado e deve ser feito manualmente depois de revisar configuração e tabela de partições.

A Flash permanece DIO 80 MHz/16 MB e PSRAM octal 40 MHz/8 MB. A integração de rede/tela excede o espaço da antiga aplicação de 1 MiB: partitions.csv prepara factory de 4 MiB em 0x10000. NVS 0x9000/0x6000 e phy_init 0xf000/0x1000 mantêm offsets/tamanhos; nenhuma NVS é apagada automaticamente. O boot fornecido pelo usuário mostra aplicação carregada em factory4MiB; o tamanho da revisão nova precisa ser conferido no próximo build.

main/idf_component.yml fixa led_strip 3.1.1, GC9A01 2.0.0, esp_lvgl_port 2.9.0, LVGL 9.4.0 e esp_websocket_client 1.8.0. O código exige ESP-IDF exatamente 5.4.4. A tentativa anterior de build pelo agente não concluiu a resolução por restrições Git/rede; o usuário posteriormente forneceu execução do principal compilado no ESP-IDF5.4.4. Os refinamentos desta rodada não mudam manifest nem lock. Revise/inclua o lock gerado pelo seu build junto ao código; preserve as dependências e patches MicroWakeWord. Não copiar managed_components de experimentos.

## Estrutura e operação

| Arquivo/módulo | Responsabilidade |
|---|---|
| main/juvenal_main.cpp | Microfone/wake, estados atômicos, buffer compartilhado, Wi-Fi e diagnóstico WAV |
| main/juvenal_ws.cpp/.h | Cliente v1, autenticação, captura/flow control, conexão por interação |
| main/juvenal_speaker.cpp/.h | I2S_NUM_1 TX, ring de 16 KiB, créditos e confirmação depois do DMA |
| main/juvenal_face_neutral.c/.h | GC9A01/LVGL, poses e boca pelo nível do PCM reproduzido |
| main/juvenal_led.c/.h | LED integrado no GPIO48/RMT, RGB externo por PWM e sinalização de boot e pausa |
| main/juvenal_web.cpp/.h/.html | Painel Basic, gravação manual, POST assíncrono e status |
| main/juvenal_config.h / exemplos | Configuração privada opcional e defaults sem segredos |
| main/juvehnal.tflite | Modelo original embarcado por EMBED_FILES, 63.520 bytes |
| components/micro_wake_word_idf | Captura I2S RX e modelo; quatro patches e licença preservados |
| main/CMakeLists.txt | Registra fontes, modelo, HTML e dependências do firmware |
| sdkconfig.defaults / partitions.csv | Referência N16R8 e tabela de aplicação ampliada |

juvenal_led.c/.h foi integrado ao build como único controlador físico do LED; não há duas tarefas disputando GPIO48. project() e binário podem continuar hello_world, nome histórico do exemplo ESP-IDF.

O MicroWakeWord controla o RX `I2S_NUM_0` e compartilha o PCM com a captura. Na conversa WebSocket, o worker aplica HPF de 80 Hz e o ganho selecionado no início da escuta, com 1,60× por padrão. O WebSocket reaproveita o buffer circular do WAV e libera cada bloco após o envio. O servidor encerra a fala pelo VAD. O limite de seis segundos vale para o WAV de diagnóstico.

Consulte o [guia WS/servidor e aceite manual](docs/10-integracao-servidor-ws.md), o [ambiente ESP-IDF](docs/03-preparacao-do-ambiente.md) e o [índice histórico](docs/README.md). Reprodução integrada, continuidade, LEDs e boca têm confirmação do usuário; recuperação de falhas, volume/persistência e demais verificações específicas permanecem separadas. Veja [fiação completa](docs/02-hardware-e-ligacoes.md) e [restauração da v0.4](docs/10-integracao-servidor-ws.md#restaurar-o-firmware-visual-v04).

## Agradecimento pelo treinamento da wake word

O modelo personalizado **`juvehnal.tflite`**, utilizado para reconhecer a palavra de ativação “Juvenal”, foi obtido com a ajuda do projeto open source **[Tater Wake Words](https://github.com/TaterTotterson/Tater-Wake-Words)**, mantido por **[TaterTotterson](https://github.com/TaterTotterson)**.

O projeto disponibiliza modelos de wake word para a comunidade e permite solicitar o treinamento de novas palavras por meio de issues no GitHub, com um processo automatizado de geração e publicação dos artefatos. No caso do Juvenal, o modelo personalizado foi disponibilizado gratuitamente, sem exigir uma infraestrutura própria de treinamento.

**Muito obrigado ao TaterTotterson e aos colaboradores por disponibilizarem esse trabalho à comunidade!**

> **Distinção técnica:** o Tater Wake Words é creditado pelo processo de solicitação/treinamento e disponibilização do modelo personalizado. O reconhecimento em tempo de execução no ESP32-S3 utiliza o componente MicroWakeWord-IDF, listado abaixo. São contribuições diferentes e complementares.

## Links e atribuições

- [ESP-IDF](https://github.com/espressif/esp-idf) — framework de desenvolvimento.
- [MicroWakeWord-IDF](https://github.com/bibidentuhanoi/MicroWakeWord-IDF) — componente de terceiros (GPLv3, com alterações locais); **não omitir seu código-fonte nem a licença**.
- [Tater Wake Words — TaterTotterson](https://github.com/TaterTotterson/Tater-Wake-Words) — projeto open source utilizado para obter o modelo personalizado da palavra “Juvenal”; catálogo e solicitações de treinamento de wake words.
- [Modelo de referência `juvehnal`](https://github.com/antonio-abrantes/microWakeWords) — arquivos TFLite e metadados.

**Licenciamento:** este firmware inclui/integra código de terceiros sob GPLv3. Antes de publicar ou distribuir o firmware completo, consulte [dependências e licenças](docs/09-dependencias-e-licencas.md) e escolha uma licença de projeto compatível. O Tater Wake Words publica seu código original e os artefatos próprios sob MIT, ressalvando licenças de componentes e modelos de terceiros. O kit não atribui automaticamente uma licença ao código próprio.

## Continuidade e timeout do servidor

A extensão de14/11/2026 mantém a conexão entre perguntas sem nova wake. O ESP informa input.ready e input.speech_started; o Python controla CONVERSATION_IDLE_TIMEOUT_SECONDS=10, cancela ao começar fala e rearma só após resposta e nova prontidão. STT/ferramentas/TTS não consomem essa contagem. O antigo teto total de180s do firmware foi removido.

É necessária atualização inicial coordenada dos dois projetos. Depois dela, mudar de10 para20s exige somente editar o .env do Python e reiniciar o serviço: nenhum novo build/flash do ESP. O usuário informou que essa continuidade passou a funcionar após a atualização dos dois projetos; cenários negativos não relatados permanecem como verificações complementares.
