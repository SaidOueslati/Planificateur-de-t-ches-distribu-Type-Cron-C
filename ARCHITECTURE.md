ARCHITECTURE DU PROJET ERRAID - TADMOR


1) Organisation Generale et Communication
On a separe le projet en deux parties : le demon (erraid) qui fait tout le travail en fond, et le client (tadmor) que l'utilisateur lance pour donner des ordres.

Pour qu'ils communiquent, on utilise deux FIFOs situes dans le dossier des pipes.

Le client ecrit dans "erraid-request-pipe" pour envoyer une commande.

Le demon lit la commande, fait ce qu'il faut, et repond dans "erraid-reply-pipe".

2) Fonctionnement du Demon (erraid)
Le demon tourne en boucle et doit gerer plusieurs choses en meme temps. On a utilise la fonction select() pour surveiller le tube de requete sans bloquer le reste du programme.

Toutes les minutes, le demon scanne le dossier "tasks" pour voir si une tache doit etre lancee selon son planning (fichier timing). Pour ne pas s'arreter pendant qu'une tache tourne, on utilise fork() pour creer un processus fils qui va executer la commande pendant que le pere continue de surveiller les messages du client.

3) Gestion des Commandes et Recursivite
C'est la partie la plus importante. On a cree une fonction recursive appelee run_command_tree(). Elle permet de gerer des commandes simples mais aussi des combinaisons complexes.
+2


Simple : On charge les arguments et on fait un execvp().


Sequence : On lance les commandes les unes apres les autres dans l'ordre.


Condition (IF) : On lance une premiere commande et on regarde son code de retour pour savoir laquelle lancer ensuite.


Pipeline : On utilise pipe() pour relier la sortie d'une commande a l'entree de la suivante et dup2() pour brancher les flux.
+1

4) Stockage des Taches et Logs
Tout est enregistre sur le disque dans le repertoire RUN_DIR (par defaut /tmp/erraid) pour que les taches restent la meme si on redemarre le demon.

Chaque tache a son dossier avec son ID. On y stocke :

Le planning binaire dans le fichier "timing".

La commande binaire dans le dossier "cmd".

Les derniers resultats dans "stdout", "stderr" et "times-exitcodes".

5) Le Client (tadmor)
Le client tadmor sert juste d'interface. Il transforme les options de l'utilisateur (comme -c, -l ou -p) en messages binaires respectant le protocole pour les envoyer au demon. Ensuite, il recupere la reponse binaire du demon et l'affiche proprement pour l'utilisateur.