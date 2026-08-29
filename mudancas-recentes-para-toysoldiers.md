# Mudanças recentes do Putorana, e como levá-las para o ToySoldiers

**Escrito em 13 de agosto de 2026.** Descreve duas mudanças feitas no Putorana
entre 10 e 11 de agosto de 2026 que interessam à base downstream em
`D:\ToySoldiers`, com o detalhe necessário para portar sem repetir a medição.

| # | Mudança | Commits | Arquivo principal | Estado no ToySoldiers |
|---|---------|---------|-------------------|----------------------|
| 1 | Domínio da integração: do volume do frustum para os raios observados | `a555f0f`, `e27d9d6` | `third_party/open_chisel/include/open_chisel/Chisel.h` | **Não portada.** Ainda usa o preenchimento de frustum |
| 2 | Reconstrução em espaço de âncora | `782b8fd`, PR #16 | `putorana/ar/Subsystem.{h,cpp}`, `recon/Reconstruction.cpp`, `worlds/openChiselWorld/OpenChiselWorld.cpp` | **Não portada.** Não existe nenhuma âncora lá |

A primeira é a que vale mais, é local a um arquivo só, e é a que o ToySoldiers
pode aplicar quase sem tradução: o `Chisel.h` de lá é o mesmo arquivo com uma
sonda mais antiga. A segunda exige tradução para Unreal, e vale ler a seção 2
antes de decidir se ela entra agora ou depois.

---

# 1. O domínio da integração: raios observados, não volume de frustum

## O sintoma, e o número que estava faltando

Integração custava 159.8 ms por frame de depth, com 4 a 5 fps em um cômodo já
escaneado. Antes de mexer em qualquer coisa foi preciso descobrir *qual*
quantidade explicava esse custo, porque o tamanho do mapa não explicava: 117
chunks mediram 13.6 ms e 30 chunks mediram 60 ms. Duas medições que parecem se
contradizer, e só param de se contradizer quando o número certo aparece.

O número certo é **quantos chunks a chamada visita**, não quantos o mapa tem.
`IntegrateDepthScan` projeta *todos* os 4096 voxels de *cada* chunk que ele
coleta, tenha aquele chunk alguma superfície perto ou não. Com a sonda no lugar:
160 a 360 chunks por frame, dos quais **88 a 94% eram vazios**, alocados,
projetados inteiros e depois coletados como lixo.

> A grandeza que compara entre cenas é **µs por chunk visitado**. Milissegundos
> crus não comparam nada: o mesmo cômodo custa cinco vezes mais olhando o
> comprimento dele do que olhando uma parede a um braço de distância. O
> `Chisel.h` do ToySoldiers já tem essa sonda, com o nome `lastFrustumChunks`.

## As duas causas

O código original monta um frustum e pede todos os chunks que ele cruza:

```cpp
Frustum frustum;
PinholeCamera cameraCopy = camera;
cameraCopy.SetNearPlane(static_cast<float>(minimum));
cameraCopy.SetFarPlane(static_cast<float>(maximum));
cameraCopy.SetupFrustum(extrinsic, &frustum);

ChunkIDList chunksIntersecting;
chunkManager.GetChunkIDsIntersecting(frustum, &chunksIntersecting);
```

Duas coisas erradas aí, e são independentes uma da outra:

1. **O far plane é o máximo da imagem inteira.** Se algum pixel viu 2.4 m, o cone
   vai a 2.4 m em *todas* as direções, inclusive naquelas onde a superfície real
   está a 0.5 m. Tudo além da superfície de cada direção é visitado à toa.
2. **Dois terços das amostras do ARCore não têm estimativa de profundidade.**
   Essas direções não contribuem superfície nem carving, e o cone as cobre do
   mesmo jeito.

O custo seguia o **volume** do cone, ou seja, crescia com o cubo do que o sensor
por acaso viu mais longe naquele frame. É por isso que aumentar o alcance era
proibitivo.

## A mudança

Os candidatos passam a vir de caminhar os **raios observados**. Cada pixel de
depth válido dá um raio, o raio é caminhado do near plane até um pouco além da
própria superfície dele, e os chunks ao longo dele são exatamente o conjunto que
este frame pode afetar.

### Por que a caminhada começa na câmera e não na banda de truncação

Esta é a parte que parece ineficiência e não é. A inversão óbvia seria coletar
só os chunks dentro da banda de truncação em volta de cada ponto de superfície.
Isso estaria errado, e errado em silêncio: o `ProjectionIntegrator` faz carving
em `surfaceDist > truncation + carvingDist`, que é **todo voxel entre a câmera e
a superfície**, não uma banda em volta dela. Coletar só a banda desligaria o
carving deixando a config dele, os contadores dele e a sonda dele todos no
lugar, reportando sucesso.

No ToySoldiers a condição de carving diverge (`truncation + diag + carvingDist`,
uma modificação local de lá), mas o argumento não muda: a faixa de carving
continua indo da câmera até perto da superfície.

### O refinamento do segundo commit: só a banda pode criar chunk

Depois da caminhada de raios sobrava um desperdício de 18 a 24%: chunks no
trecho de carving que ainda não existiam. Fazer carving em um chunk não alocado
não tem nada para remover, então criá-lo custa uma alocação mais uma passada
completa de 4096 voxels para descobrir que ele continua vazio, seguida de coleta
de lixo.

Então a caminhada passa a registrar, por candidato, se **algum** raio pôs a banda
de truncação dele ali. Chunks que já existem são integrados como antes, tenham
sido alcançados de onde for, porque fazer carving neles é justamente o ponto.
Chunks que não existem só são criados se a banda pediu. A permissão é a união
entre os raios: a superfície de um raio caindo no chunk basta, mesmo que dez
outros só estivessem de passagem.

Sem mudança de correção. Um chunk que deveria ser carvado mas não existe não
tinha nada para carvar de qualquer forma.

## O código final, para copiar

Substitui o bloco do frustum citado acima. `candidateChunks` é membro da classe,
não local.

```cpp
// no topo do arquivo
#include <algorithm>
#include <cmath>
#include <unordered_map>

// ...

const int depthWidth = depthImage->GetWidth();
const int depthHeight = depthImage->GetHeight();
const Intrinsics& intrinsics = camera.GetIntrinsics();
const float fx = intrinsics.GetFx();
const float fy = intrinsics.GetFy();
const float cx = intrinsics.GetCx();
const float cy = intrinsics.GetCy();

const Eigen::Vector3i chunkVoxels = chunkManager.GetChunkSize();
const float voxelResolution = chunkManager.GetResolution();
const float chunkExtent =
        std::min(std::min(chunkVoxels.x(), chunkVoxels.y()), chunkVoxels.z()) *
        voxelResolution;

// Meio chunk, para a caminhada não conseguir pular um. Amostrar o segmento
// mais fino que isso só repete IDs de chunk.
const float stepMetres = 0.5f * chunkExtent;

// Pixels vizinhos que caem no mesmo chunk são o mesmo raio, para este efeito.
// No far plane um chunk ocupa chunkExtent metros, o que dá este tanto de
// pixels; andar metade disso também não pula chunk lateralmente.
int pixelStride = 1;
if (maximum > 0.0f)
{
    const float pixelsPerChunk = chunkExtent * fx / static_cast<float>(maximum);
    pixelStride = std::max(1, static_cast<int>(0.5f * pixelsPerChunk));
}

// Reusado entre chamadas: isto é por frame, e senão seria alocar e liberar
// algumas centenas de nós sessenta vezes por segundo.
candidateChunks.clear();
ChunkIDList chunksIntersecting;

for (int row = 0; row < depthHeight; row += pixelStride)
{
    for (int col = 0; col < depthWidth; col += pixelStride)
    {
        const float depth = static_cast<float>(depthImage->DepthAt(row, col));
        // NaN é o "sem estimativa aqui" do ARCore, que é a maior parte da
        // imagem. Nenhum raio, e é esse o ponto.
        if (std::isnan(depth) || depth <= 0.0f)
        {
            continue;
        }

        // Pixel para raio unitário em espaço de câmera. O espaço de câmera do
        // Chisel tem +Z para frente, que é o que o flip Y/Z do extrinsic já
        // arrumou.
        const Vec3 direction((static_cast<float>(col) - cx) / fx,
                             (static_cast<float>(row) - cy) / fy,
                             1.0f);

        // Passa da superfície por uma truncação, para o lado de trás da banda
        // entrar. A ponta de perto é o near plane do frustum e não zero: mais
        // perto que isso é dentro do telefone.
        const float truncation =
                integrator.GetTruncator().GetTruncationDistance(depth);
        const float rayEnd = depth + truncation + chunkExtent;
        const float rayStart = std::max(static_cast<float>(minimum), stepMetres);

        // Onde a banda começa. Dentro dela um chunk pode ser CRIADO, porque é
        // onde superfície nova aparece. Fora dela, mais perto da câmera, a
        // única coisa que pode acontecer é carving.
        const float bandBegins = depth - truncation - chunkExtent;

        for (float t = rayStart; t <= rayEnd; t += stepMetres)
        {
            const Vec3 pointInCamera = direction * t;
            const Vec3 point = extrinsic * pointInCamera;
            const ChunkID id = chunkManager.GetIDAt(point);
            const bool mayAllocate = t >= bandBegins;

            const auto inserted = candidateChunks.insert({id, mayAllocate});
            if (inserted.second)
            {
                chunksIntersecting.push_back(id);
            }
            else if (mayAllocate)
            {
                // Chunk alcançado por dois raios, um deles com a superfície
                // aqui. A permissão é a união.
                inserted.first->second = true;
            }
        }
    }
}

lastFrustumChunks = chunksIntersecting.size();   // nome da sonda no ToySoldiers
```

E, no laço que já existe logo abaixo, o portão de criação:

```cpp
mutex.lock();
if (!chunkManager.HasChunk(chunkID))
{
   // Só a banda constrói. Um chunk inexistente alcançado apenas pelo trecho
   // de carving de algum raio não tem nada para carvar.
   if (!candidateChunks[chunkID])
   {
       mutex.unlock();
       continue;
   }
   chunkNew = true;
   chunkManager.CreateChunk(chunkID);
}
```

Mais o membro, em `protected:`:

```cpp
// O set de dedup da caminhada, membro só para os buckets sobreviverem entre
// frames. O valor é se aquele chunk pode ser CRIADO: true quando algum raio
// pôs a banda de truncação ali, false quando todo raio que o alcançou estava
// só passando rumo a uma superfície mais longe.
std::unordered_map<ChunkID, bool, ChunkHasher> candidateChunks;
```

## O que foi medido, depois

Mesmo alcance, mesmo tamanho de mapa:

| | antes | depois |
|---|---|---|
| integrate | 159.8 ms | 4.8 ms |
| chunks/frame | 160 a 360 | 20 a 26, depois 16 a 18 |
| desperdício | 88 a 94% | 18 a 24% |
| frame rate | 4 a 5 fps | 30 fps |

O custo agora segue a superfície observada em vez do volume do cone, que é o que
permite o alcance crescer sem pagar cubicamente por ele.

## O que isso custa

Carving demora mais para disparar e quer mais movimento e mais amostragem antes
de disparar. O `pixelStride` é o motivo: um chunk em espaço livre só é carvado
quando um raio amostrado passa por ele, e o stride pula raios que o
preenchimento de volume cobria de graça. Julgado como troca boa no aparelho.

## Port para o ToySoldiers: o que já foi verificado

Arquivo alvo:
`D:\ToySoldiers\Plugins\Putorana\Source\PutoranaRecon\openchisel\include\open_chisel\Chisel.h`,
função `IntegrateDepthScan`, por volta da linha 65. Está com o preenchimento de
frustum intacto.

Todos os símbolos que a caminhada usa existem lá, conferidos um a um:

- `ChunkManager::GetIDAt(const Vec3&)`, `GetChunkSize()`, `GetResolution()`
- `ProjectionIntegrator::GetTruncator()`
- `DepthImage::DepthAt(int row, int col)`
- `PinholeCamera::GetIntrinsics()`
- `ChunkHasher` (`ChunkManager.h`)

Pontos de atenção, em ordem de risco:

1. **Não toque em `IntegrateDepthScanColor`.** No Putorana a cor é fundida dentro
   do caminho de depth, então só `IntegrateDepthScan` é chamada e só ela precisa
   da caminhada. A variante colorida continua com o frustum antigo nas duas
   bases. Se o ToySoldiers chamar a variante colorida, a mudança não terá efeito
   nenhum e o motivo não será óbvio.
2. **A sonda tem outro nome.** Lá é `lastFrustumChunks` /
   `GetLastFrustumChunks()`; aqui virou `lastChunksTouched` mais
   `lastChunksDiscarded`, `lastFrustumNear` e `lastFrustumFar`. Vale trazer pelo
   menos `lastChunksDiscarded` junto (`garbageChunks.size()`), porque é o número
   que diz se o port funcionou: ele tem que cair de ~90% para ~20%.
3. **A câmera passada precisa ser a de depth.** A caminhada lê `GetWidth()` e
   `GetHeight()` da imagem de depth e `fx/fy/cx/cy` do `camera`. Se os dois
   descreverem resoluções diferentes, os raios saem tortos. No Putorana o call
   site passa `impl.camera`, que é montada a partir das intrínsecas de depth.
   Conferir o call site equivalente em `putorana/recon/Reconstruction.cpp` de lá.
4. **NaN é obrigatório.** A caminhada depende de "sem estimativa" chegar como
   NaN. O `Reconstruction.cpp` do ToySoldiers já escreve `kNaN` nos casos de
   descarte, então isso está de pé. Se algum caminho lá escrever 0.0 em vez de
   NaN, o guard `depth <= 0.0f` cobre.
5. **O `printf("CHISEL: Integrating a scan\n")`** que ainda está no topo da
   função lá é ruído por frame. Momento óbvio de tirar.

Sonda para confirmar o port, no aparelho: chunks visitados por frame e a fração
descartada. Se os visitados caírem para a casa das dezenas e a fração descartada
para ~20%, funcionou. Se os visitados caírem mas o tempo não, o gargalo era
outro e o número novo vai dizer qual.

---

# 2. A reconstrução vive em espaço de âncora

## O sintoma

Alt-tab e volta: a geometria voltava deslocada, encaixava no lugar um momento
depois quando a relocalização convergia, e deixava a cópia deslocada para trás
como fantasma permanente.

## A causa

O ARCore reposiciona o próprio world frame quando melhora o entendimento que ele
tem da cena. A pose de uma âncora é a **única** coisa que ele carrega junto com
essa correção. Guardar poses cruas em uma grade fixa faz a correção deixar a
grade para trás.

## O desenho

Uma `ArAnchor` local, criada uma vez, no primeiro frame com tracking bom, e
mantida pela vida inteira da sessão. Tudo que precisa ficar parado é guardado
relativo a ela.

Quatro decisões que não são óbvias:

**A âncora é criada na POSIÇÃO da câmera, com rotação identidade.** Não na pose
da câmera. O world frame do ARCore é alinhado à gravidade, e a grade de voxels é
alinhada aos eixos de qualquer frame que receba. Pegar a rotação da câmera
inclinaria a grade conforme o telefone estava sendo segurado naquele instante, e
isso não é cosmético: uma parede plana passa a cortar os chunks na diagonal em
vez de correr ao longo deles, o que multiplica os chunks que um frame toca, e
integração é por voxel de cada chunk tocado. A posição é tomada para a âncora
ficar perto da geometria, que é onde a correção dela é mais precisa.

**O portão de integração é `anchorTracking`, não `frame.tracking`.** São
perguntas diferentes e a diferença é a razão inteira do campo existir.
`tracking` responde "o ARCore sabe onde o aparelho está", e fica true um ou dois
frames depois de um resume. `anchorTracking` responde "o ARCore já reconciliou
onde ele está agora com onde ele estava antes", que é o que a relocalização faz e
demora mais. Integrar na janela entre os dois é o que escrevia o fantasma.

**A pose da âncora é relida todo frame.** Essa releitura *é* o mecanismo pelo
qual a mudança inteira existe: quando o ARCore reposiciona o world frame dele, a
pose da âncora nesse frame é o que se move para compensar. Cachear reintroduz o
bug em uma forma mais lenta.

**Os nós de chunk penduram em um único `ReconstructionRoot`** que carrega a pose
da âncora. Assim uma correção é uma atribuição, e não uma reescrita de todo nó de
chunk. Chunks reportam origem em espaço de âncora; o pai é o que leva de volta
para espaço de mundo.

## As peças, e onde estão

| Peça | Arquivo |
|---|---|
| Ciclo de vida da âncora, `UpdateAnchor()` | `putorana/ar/Subsystem.cpp:378` |
| `CameraFrame::anchorPose` e `anchorTracking`, documentados | `putorana/ar/Subsystem.h:455` |
| `RelativeTo(anchor, pose)`, a conversão para espaço de âncora | `putorana/recon/Reconstruction.cpp:94` |
| `WorldFromAnchor(pose)` | `worlds/openChiselWorld/OpenChiselWorld.cpp:209` |
| O portão e a atribuição do root, por frame | `worlds/openChiselWorld/OpenChiselWorld.cpp:640` |

O núcleo matemático é uma composição rígida só:

```
q = conj(q_ancora) * q_pose
t = conj(q_ancora) * (t_pose - t_ancora)
```

Com a inversa completa do quaternion, e não só a diferença de translação, mesmo a
âncora sendo criada com rotação identidade: a correção do ARCore a uma âncora
pode incluir rotação, e essa correção é exatamente o evento que isto existe para
absorver.

Ciclo de vida, resumido: criada uma vez e mantida pela vida da sessão,
**inclusive através de um pause** (o pause pausa a sessão, e âncoras morrem com a
sessão, não com o pause). Recriar a cada resume derrotaria o objetivo, já que uma
âncora nova é colocada no frame em que o ARCore acredita naquele momento. No
destrutor, `ArAnchor_detach` e depois `ArAnchor_release`, antes da sessão.

Existe uma sonda que dispara na mudança, não por frame, imprimindo o quanto a
rotação da âncora está fora da identidade em graus. Ela existe porque nada
promete que o ARCore devolve a mesma rotação com que a âncora foi criada, e o
efeito de uma âncora rotacionada é o corte diagonal dos chunks descrito acima.

## Port para o ToySoldiers: o que muda

O ToySoldiers hoje não tem âncora nenhuma. Ele já fala a API C do ARCore direto
(`ArSession`, `ArCamera_getPose`, `ArPose_getPoseRaw` em
`ReconstructionSubsystem.cpp:578`), então as chamadas de âncora são as mesmas:
`ArSession_acquireNewAnchor`, `ArAnchor_getTrackingState`, `ArAnchor_getPose`,
`ArAnchor_detach`, `ArAnchor_release`. O `UpdateAnchor()` daqui é copiável quase
literalmente para dentro do subsystem de lá.

O que exige tradução:

1. **O equivalente do `ReconstructionRoot`.** Lá os `AReconChunkActor` são
   posicionados com `Actor->SetActorTransform(FTransform(Origin) *
   TrackingToWorld)` (`ReconstructionSubsystem.cpp:921`), um por chunk, em
   espaço de tracking. Com a âncora, `Origin` passa a ser espaço de âncora e a
   composição vira `FTransform(Origin) * AnchorToTracking * TrackingToWorld`. O
   caminho barato é um único ator raiz, com todos os chunk actors anexados a
   ele, e só o transform dele reatribuído por frame. Mexer em N atores por frame
   é o que o `ReconstructionRoot` existe para evitar.
2. **A mesma composição vale para o raycast.** As conversões em
   `ReconstructionSubsystem.cpp:819` a `847` levam hit e normal de espaço de
   tracking para mundo; com a âncora entra mais um fator no meio, porque o TSDF
   passa a responder em espaço de âncora.
3. **A conversão de eixos.** Lá já existe `FVector(-z, x, y) * 100.0f`. A âncora
   não muda essa conversão, ela só acrescenta um frame antes dela. Vale ter isso
   claro na cabeça antes de escrever, porque é onde erros de sinal se escondem.
4. **`UARPin` é a alternativa da Unreal**, e não recomendo aqui: a base de lá já
   ignora a camada AR da Unreal para pose e depth, e misturar as duas coloca dois
   donos no mesmo dado.

Vale notar que o portão `anchorTracking` sozinho, sem nada de espaço de âncora,
já vale alguma coisa: ele impede o fantasma de ser escrito, mesmo que a grade
continue sem seguir a correção. Se o port completo não couber agora, esse pedaço
cabe.

---

# Ordem sugerida

1. **A caminhada de raios primeiro**, sozinha, com a sonda de chunks visitados e
   descartados junto. É local a um arquivo, é reversível, e o número diz na hora
   se pegou.
2. **O portão de criação** (`e27d9d6`) depois, como segundo passo separado. Ele
   depende da caminhada e é uma medição própria.
3. **A âncora por último**, e só se o roadmap de lá precisar sobreviver a
   resume ou a relocalização. Ela toca mais arquivos e é a que mais diverge
   entre Android nativo e Unreal.

Uma mudança por medição. Foi assim que estes números apareceram legíveis.

# Referências

Commits, em ordem cronológica:

- `782b8fd` **Anchor the reconstruction, and measure what integration actually
  walks.** As sondas, a âncora e o tap-to-spawn. A mensagem de commit tem o
  raciocínio completo.
- `a555f0f` **Integrate along the observed rays instead of filling the frustum.**
  A caminhada de raios, com números antes e depois.
- `e27d9d6` **Only the truncation band may create a chunk.** O portão de criação.
- `4112c44` merge do PR #16 (`local_anchor`).

As mensagens desses commits são a fonte primária, e são mais longas que este
documento em alguns pontos. `git show <hash>` para lê-las.
