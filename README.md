# MyFS – Trabalho Prático de Sistemas Operacionais

Implementação de um sistema de arquivos simples (MyFS) para o simulador fornecido pelo professor. Todo o código está em `myfs.c`. Os demais arquivos do simulador não foram alterados.

## Compilar e executar

No Linux (ou WSL):

```bash
gcc -Wall -o myfs main.c myfs.c disk.c inode.c vfs.c util.c
./myfs
```

## Exemplo de uso pelo menu

1. **Criar e conectar o disco:** `D` → `B` → `disco.dsk` → `50`, depois `C` → `disco.dsk` → `<`
2. **Formatar:** `F` → `F` → disco `0`, FS ID `1`, bloco de `4` setores
3. **Montar:** `M` → `0` → `1` → `<`
4. **Arquivos:** `I` → `O` → `/doc1`, `W` (escrever), `R` (ler), `C` (fechar)
5. **Diretório raiz:** `R` → `O` → `/` → `L` (listar)
6. **Desmontar:** `F` → `U`

