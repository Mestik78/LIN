# Ejercicio 4
## 1. ¿Por qué la melodía se reproduce una sola vez al cargar el módulo del kernel?
Porque solo se planifica el trabajo al cargarse el módulo, una vez completada la ejecución no tiene motivo para repetirse.
## 2. ¿Qué cambio debería realizarse en la implementación para que la melodía se reprodujera más rápido (por ejemplo al doble de velocidad)?
En la función calculate_delay_ms podría hacerse un último cálculo antes del return que disminuyese el valor retornado, haciendo que cada nota dure menos. Para que se reprodujera al doble de velocidad se podría hacer `return total / 2;`.
## 3. ¿Qué sucede si intentamos descargar el módulo mientras la melodía está aún reproduciéndose? ¿Cómo se consigue este comportamiento?
pwm_module_exit invoca flush_work, así que el módulo espera a que termine la ejecución del trabajo antes de descargarse.
