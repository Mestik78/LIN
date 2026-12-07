# Ejercicio 3
## 2. ¿Qué diferencias existen entre el módulo del kernel workqueue1.c y workqueue2.c en lo que respecta a la workqueue empleada para diferir trabajo? ¿Se insertan las tareas diferidas en la misma cola?
workqueue1.c enlista la tarea en el workqueue general de la cpu, mientras que workqueue2.c usa su propia workqueue privada.
## 3. ¿Cuál es el propósito de la estructura específica (my_work_t) definida en el ejemplo worqueue3.c ?
La estructura my_work_t expande la estructura work_struct para poder almacenar parámetros adicionales. Al castear de nuevo work a my_work_t dentro de la función del trabajo se recuperan los datos que estaban almacenados de forma adyacente en memoria.
