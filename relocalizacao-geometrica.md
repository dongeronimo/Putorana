# Relocalização Geométrica

**Log de pesquisa, 11 de agosto de 2026.** Um dia de trabalho sobre as issues #13
(serializar o TSDF) e #14 (voltar para um cômodo já escaneado), transcrito como
diálogo. O ruído de ferramenta foi cortado; o que ficou é onde as decisões
técnicas foram tomadas e por quê.

Vale dizer o que este documento não é: não é uma vitória. A issue #14 não está
pronta. O que está registrado aqui é uma sequência de hipóteses testadas, três
delas descartadas, e o plano que sobreviveu. Uma delas foi descartada por
medição no aparelho, e era um estágio inteiro do plano escrito antes.

---

## Ato 1: a serialização, e a pergunta que virou instrumento

A issue #13 (salvar, carregar e apagar um cômodo escaneado) é encanamento. Foi
construída em algumas horas: formato binário com versão, compressão deflate com
os voxels separados em planos (razão medida de 7.3x, 3.4 MiB virando 0.5 MiB),
escrita atômica, e a UI de CRUD. Isso é o tipo de trabalho em que uma IA é
rápida e em que não há muito o que discutir.

O interessante veio depois, quando foi hora de saber se funcionava.

> **Luciano:** estou com dificuldades pra testar se a reconstrução foi carregada
> com sucesso. eu ACHO que ela veio com o eixo errado, mas não consegui testar. E
> não sei como formular sondas de teste, principalmente pq meu quarto tá escuro
> pq meu bebe ta dormindo nele.

> **Claude:** Vou falsificar sua hipótese com uma sonda, não com o olho. Olhando
> o código de serialização, não existe permutação de eixos: o índice linear do
> voxel é o mesmo na escrita e na leitura. O suspeito muito mais provável é
> outro, e não é um bug. O mapa é gravado em espaço de âncora, e o frame do
> ARCore é alinhado à gravidade mas com heading definido por para onde o telefone
> apontava quando a sessão começou. Duas execuções do app, dois headings. Se você
> reiniciou segurando o telefone virado, isso dá quase 90 graus e lê exatamente
> como "eixo errado".

A hipótese estava errada, mas a **pergunta** estava certa, e ela é a pergunta
mais valiosa do dia: *como eu sei?* A resposta foi construir uma impressão
digital do mapa, registrada nos dois lados da ida e volta: um hash dos bytes
crus, somado entre chunks para não depender da ordem de iteração, mais a caixa
envolvente dos voxels observados eixo por eixo.

```
save "Teste": digest 31eeee4e03c951c8, 72 chunks, 40115 voxels observados,
              bounds x[-2.86, 1.74] y[-1.94, -0.02] z[-2.58, 0.06] m
load "Teste": digest 31eeee4e03c951c8, 72 chunks, 40115 voxels observados,
              bounds x[-2.86, 1.74] y[-1.94, -0.02] z[-2.58, 0.06] m
```

Idênticos. E a caixa envolvente responde a pergunta do eixo sem depender de
olhar para nada: o Y vai de -1.94 a -0.02, ou seja, o quarto inteiro abaixo da
âncora, que fica na altura da câmera. Se Y e Z estivessem trocados, os intervalos
teriam trocado de lugar.

**O que isso mudou:** a partir daí, "o arquivo está certo" e "o mapa está no
lugar errado na tela" viraram duas perguntas separadas, com respostas
independentes. Sem isso, as duas se confundem, e a segunda é esperada e correta
até a issue #14 existir.

---

## Ato 2: matando um estágio do próprio plano

A issue #14, escrita semanas antes, propunha derivar o yaw de um histograma de
normais de parede: interiores são majoritariamente Manhattan, então o pico do
histograma dobrado em um quarto de volta dá o yaw a menos de 90 graus, deixando
quatro candidatos baratos de testar.

Foi implementada a sonda e medida no quarto real.

> **Luciano:** quanto ao Manhattan, acho que no mundo real isso não vai funcionar
> não. O quarto em que eu estou é cluttered, como coisas do mundo real são,
> banheiros tb serão cluttered, terão pias, armarios, assentos sanitários,
> blindex.

> **Claude:** A medição te dá razão, mas antes de enterrar a ideia quero
> falsificar a *minha* sonda, não só a hipótese: eu contei uma normal por
> vértice, sem peso de área, o que faz um triângulo grande de parede valer o
> mesmo que um triângulo minúsculo de bicho de pelúcia. Isso sozinho pode
> explicar o resultado.

Resultado, no mesmo quarto, com normais de face e peso por área:

```
por ÁREA:       16% de 5.0 m2 de parede dentro de 5 graus do pico
por CONTAGEM:   13% de 8765 triângulos
ruído uniforme: 12%
```

O instrumento **estava** enviesado: consertá-lo moveu 13% para 16%. E consertá-lo
não salvou o método. Um pico a 1.33x do acaso não dá quatro candidatos, dá quatro
palpites. Havia ainda só 5 m² de superfície quase vertical no scan inteiro, onde
um quarto de 4x3 tem uns 20 m² de parede na altura do peito, e boa parte desses 5
m² é lateral de móvel.

**O que isso mudou:** um estágio inteiro do plano foi descartado. E o ponto que
importa para quem lê isto de fora: **o plano era bom, foi escrito por quem
conhece o problema, e estava errado de um jeito que só conhecimento de campo
pega.** Uma implementação fiel à issue teria construído o estágio Manhattan, ele
teria passado nos testes de mesa, e teria falhado num banheiro de cliente.

---

## Ato 3: os planos do ARCore, e a sonda cega pela segunda vez

O substituto proposto para o Manhattan foi detecção de planos do ARCore, que o
projeto nunca tinha usado. Um plano detectado é por definição uma região grande e
chata, que é exatamente o que entulho não é.

Primeira medição, desanimadora: horizontal crescia firme (5.7 para 22.7 m²)
enquanto vertical travava em 0.6 m². Parecia que o ARCore não achava parede.

Só que a sonda disparava quando a **contagem** de planos mudava, e o ARCore
cresce um plano muito mais vezes do que adiciona um. Uma parede pode ir de um
retalho de 0.9 m² para a superfície inteira com a contagem parada em dois.

Corrigida a sonda para disparar por **área**, com o telefone apontado para a
parede em vez de para o chão:

```
vertical total:  0.4 → 3.9 m2 em ~7 segundos (4 planos)
maior vertical:  0.4 → 1.9 m2, depois 2.7 m2
```

**O que isso mudou:** o pessimismo foi retirado. Mas é a segunda vez no mesmo dia
que o instrumento, e não o mundo, era o problema. Isso virou regra de trabalho:
antes de aceitar uma medição desanimadora, medir o medidor.

---

## Ato 4: a pergunta que reverteu uma recomendação

A conversa começou a derivar para segmentação, e foi interrompida.

> **Luciano:** eu cheguei a pensar em segmentação, segmentar as paredes, os
> chãos. Minha ideia original era por taxa de variação da normal: taxas de
> variação grandes fazendo a fronteira entre os segmentos (não posso fazer
> meramente a normal pq aí não consigo pegar um vaso sanitário ou outras
> superficies curvas). Mas eu não entendo como isso ajudaria a me relocalizar
> numa sala que eu já tenho gravada.

> **Claude:** Você está certo em desconfiar. Segmentação não está no caminho
> crítico. Pontuar um palpite não precisa de primitiva nenhuma: o TSDF **já é**
> um campo de distância, então pego pontos do scan ao vivo, aplico a
> transformação candidata, consulto a distância no mapa guardado e somo os
> quadrados. Plano e segmentação só ajudam no **palpite inicial**, e são um
> atalho opcional. Eu estava derivando para lá porque o atalho parecia barato.

Vale notar o que isso economiza: a metade cara do ICP clássico é a busca de
correspondências, e num campo de distância não existe nenhuma para fazer. A
representação que já estava no projeto paga por si aqui.

**O que isso mudou:** o método voltou a ser denso, sem segmentação, sem Manhattan
e sem depender de plano vertical. Uma recomendação minha foi revertida por uma
pergunta de quatro linhas.

---

## Ato 5: o clutter, e por que não precisa de rede neural

> **Claude:** O clutter mata o histograma Manhattan e ajuda o casamento denso.
> Uma sala retangular vazia é genuinamente ambígua; porta, janela, quina, vaso
> sanitário e armário quebram a simetria.

> **Luciano:** não assuma que todo o clutter é constante. no caso do meu quarto
> brinquedos mudam toda hora de lugar, mesa e armário não. Não vejo jeito de
> distinguir clutter sem algum tipo de rede neural e não to querendo comprar esse
> barulho agora. Por ex, tá scaneando um banheiro e a ordem das tranqueiras em
> cima da pia muda de um scan pro outro. Isso é muito comum.

A frase estava leviana e a correção é justa: clutter **estável** ajuda, clutter
**instável** atrapalha, e não dá para distinguir a priori. Mas a resposta não é
rede neural, é estimação robusta, e ela é barata:

- **Na busca grossa, pontuar concordância e não discordância.** Um brinquedo que
  mudou de lugar contribui zero no lugar velho e zero no novo, mas não subtrai.
  Ele deixa de votar; quem vota é parede, mesa e armário.
- **No refinamento, perda robusta** no lugar de mínimos quadrados. Uma linha na
  ponderação. Sem isso, uma pilha de toalhas que mudou de canto puxa o
  alinhamento inteiro.

E cai um brinde que serve ao produto: **a fração de pontos que concordou é uma
medida direta de quanto do cômodo continua igual.** Num app de orçamento de obra,
"72% desta sala está como estava na última visita" é informação que o cliente
quer.

---

## Ato 6: o colchão, o chão, e duas ideias mortas em uma frase

> **Luciano:** como saberemos o que é piso sem os planos? Por exemplo no meu
> quarto como vc vai distinguir entre o colchão e o chão? Ambos são chapas
> horizontais. E como vai lidar com o ruído ainda presente e relevante? existem
> pequenas bolhas, resultantes do sensor merda da samsung.

> **Claude:** Plano não distingue colchão de chão, o ARCore reporta os dois como
> horizontal virado para cima e não rotula nenhum. O que plano resolve é a outra
> metade: bolha. Um plano é um ajuste, não um voxel, então as bolhinhas
> simplesmente não entram nele.
>
> Mas o ponto que desarma o colchão é outro: **o que importa é os dois scans
> escolherem a MESMA superfície, não que ela seja o chão de verdade.** Se os dois
> pegarem o topo do colchão, o alinhamento vertical continua certo. E o resto do
> risco some se a gente não confiar no piso para o eixo vertical, incluindo a
> translação vertical nas incógnitas do refinamento. O piso vira só "de que
> altura eu corto a fatia".

Foi proposto então um desempate: a altura da câmera. Uma pessoa segurando o
telefone anda no chão, então o piso ficaria a uma distância mais ou menos
constante abaixo da trajetória.

> **Luciano:** não se ele abaixar pra filmar buraco e canto... [e sobre escanear
> sentado] como eu faço nos meus testes no quarto a maioria das vezes.

Morta na chegada, ao custo de uma frase. Esse é o padrão do dia inteiro: uma
ideia razoável no papel encontra dez segundos de conhecimento de campo.

---

## Ato 7: onde estão as semanas

> **Luciano:** mas vai ser um trabalho do caralho, semanas, como vc disse. O que
> acha?

> **Claude:** Sendo honesto sobre onde vão as semanas: **o código são dias, a
> calibração são semanas, e as semanas são dominadas por produzir dado de teste.**
> Correlação grossa robusta são umas 200 linhas. Refinamento Gauss-Newton contra
> o SDF, umas 150. Nada disso é semanas. O que é semanas é você descobrir que um
> limiar está errado, mexer, e ter que **varrer o quarto de novo** para saber se
> melhorou. Com um bebê dormindo no quarto.
>
> Então a coisa de maior alavancagem não é escrever o casador mais rápido, é
> matar esse laço.

Daí saiu a escada de teste, que é o plano de trabalho real:

1. **Auto-casamento sintético.** Pegar o mapa gravado, aplicar uma rotação e
   translação conhecidas, mandar o casador achar, comparar com o que foi
   aplicado. Verdade absoluta de graça, zero varredura, e pega todo bug mecânico
   (eixo trocado, inversa invertida, sinal de yaw) antes de qualquer dado real
   entrar na conta.
2. **Par real.** Gravar o cômodo duas vezes, em iluminação diferente, começando
   de pontos diferentes, com as tranqueiras mexidas de propósito. Isso exercita
   as três variáveis que importam: âncora diferente, TSDF diferente, cena mudada.

O degrau 1 é onde vai a maior parte do tempo de depuração, e ele não custa
varredura nenhuma.

---

## Se código é commodity, o que sobra

A premissa está certa e hoje é evidência dela, não contra ela. A serialização
inteira, formato binário versionado, compressão medida, escrita atômica e a UI de
CRUD, saiu em horas. Isso era um sprint alguns anos atrás. Essa capacidade
deixou de ser diferencial e não volta a ser.

Então a pergunta útil não é se a IA acelera (acelera), nem se o humano ainda
agrega (agrega, mas isso é conversa de autoestima). A pergunta é: **o que
acumulou hoje que não é código, e a aceleração dissolve isso também?**

Quatro coisas acumularam, e nenhuma delas é um arquivo `.cpp`:

**1. Três becos sem saída, com número.** Yaw por histograma Manhattan mede 1.33x
o ruído uniforme num quarto real. Detecção de piso por histograma de altura dá 6
a 8% de confiança. Desempate por altura de câmera não sobrevive a quem escaneia
sentado. Quem começar amanhã com uma IA melhor **não sabe disso** e vai gastar as
mesmas semanas descobrindo. Resultado negativo é ativo, e é o tipo de ativo que
só acumula em tempo de calendário.

**2. O aparato de medição.** Impressão digital de ida e volta, sonda de forma,
sonda de plano, e a disciplina de medir o medidor antes de acreditar na medida
(que salvou o dia duas vezes). Isso é barato de escrever e caro de saber que
precisa existir.

**3. Conhecimento de campo, gravado como decisão.** Que banheiro de obra é
apinhado. Que brinquedo anda e armário não. Que a mesma sala escaneada duas vezes
tem duas âncoras diferentes porque a pessoa entra por onde entra. Cada uma dessas
matou uma ideia razoável no papel em dez segundos.

**4. O fluxo do cliente.** Saber que o usuário abre a obra de uma lista é o que
faz "que sala é esta?" nunca ser perguntado, e reconhecimento de lugar é a metade
cara do problema. Uma frase de conversa com cliente apagou o subproblema mais
difícil da issue inteira.

### O que a aceleração não toca

O gargalo de hoje não foi digitar. Foi medir num aparelho real, descobrir duas
vezes que o instrumento estava errado, e precisar de **duas gravações do mesmo
cômodo em dias diferentes** para poder avaliar qualquer coisa. O último não se
gera, não se paraleliza e não se pede num prompt. É a mesma razão pela qual
direção autônoma demora: o relógio é ditado pela realidade física, não pela
velocidade de escrita.

### A parte desconfortável, que também é verdade

**A IA é empate entre concorrentes.** Os dois lados têm. Ela não dá vantagem a
ninguém, ela remove código da lista de vantagens possíveis. Então tudo que
sobrar de fosso tem que estar nos quatro itens acima, e se o valor deste produto
estivesse no engine (o renderer Vulkan, a integração TSDF, o formato de arquivo),
o medo estaria certo e a corrida já estaria perdida. Essas partes são commodity
agora e hoje provou isso.

A aposta é que o valor está na pesquisa de relocalização, no conhecimento de
campo e no acesso ao cliente. O que aconteceu hoje sustenta a aposta: o código
levou horas, a pesquisa levou o dia, e a pesquisa esbarrou em realidade física
três vezes.

O risco real, então, não é tecnológico. É alguém com o mesmo acesso a obra e a
cliente. Contra esse, a IA não protege ninguém, e a vantagem é quem começou a
acumular resultado negativo primeiro.

---

### Estado no fim do dia

**Pronto e verificado no aparelho:** serialização do TSDF com CRUD completo,
carregamento em modo somente leitura com toggle de captura, impressão digital de
ida e volta, extração de forma do mapa (piso, planta baixa, histograma de
paredes), leitura de planos do ARCore em espaço de âncora.

**Descartado com medição:** yaw por histograma Manhattan.

**Próximo:** renderizar os planos com toggles para julgamento visual, altura do
piso no formato, o laço de avaliação offline, e então o casador denso.
