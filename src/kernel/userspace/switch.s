.section .text
.global switch_context            # void switch_context(uint32_t *save_esp, uint32_t new_esp)
switch_context:
    movl 4(%esp), %eax
    movl 8(%esp), %edx
    pushl %ebp
    pushl %ebx
    pushl %esi
    pushl %edi
    movl %esp, (%eax)             # save this task's stack pointer
    movl %edx, %esp               # switch stacks
    popl %edi
    popl %esi
    popl %ebx
    popl %ebp
    ret                           # resumes where the other task last called switch_context